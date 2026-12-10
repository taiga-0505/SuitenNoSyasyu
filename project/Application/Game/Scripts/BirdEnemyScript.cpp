#include "EnemyBaseScript.h"
#include "ECS/ScriptRegistry.h"
#include "ECS/TransformComponent.h"
#include "ECS/CameraComponent.h"
#include "ECS/ColliderComponent.h"
#include "ECS/PrimitiveMeshComponent.h"
#include "ECS/NativeScriptComponent.h"
#include "ECS/WaterComponent.h"
#include "Common/Log/Log.h"
#include "Scene.h"
#include "Game/Framework/PlayerMotionTracker.h"
#include "Game/Framework/PlayerActions.h"
#include "Game/Framework/StateMachine.h"
#include "Game/Framework/TuningTable.h"
#include "Game/Framework/WaterCameraFx.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <random>
#include <vector>

#include "Game/Framework/TagCodec.h"
#if RC_ENABLE_IMGUI
#include "imgui/imgui.h"
#endif

// ============================================================================
// 鳥（羽を飛ばす敵）
//
//   - 水上の空を飛ぶ。自機の前方 preferredDistance・上空 flyHeight の位置へ回り込む
//   - 射程内で前方にいると、翼を高く振り上げて「ため」→ 翼を振り下ろして羽根を扇状に放つ
//   - 羽根（FeatherScript）は自機に届くと HP を削る。撃ち落とせる
//   - 1 回撃つごとに自機の正面を横切って反対側へ移る（同じ位置から撃ち続けない）
//
//   サメ（水面を突っ込む）・船（遠くから砲撃）・タコ（墨で視界）に対して、
//   鳥は「上から」来る。照準を上へ振らせることで、水面ばかり見ていられなくする。
//
//   見た目は 2 通り（スポナーの modelPath で切り替わる）：
//     モデル     … Resources/model/bird/bird.glb（スキン付き 1 体）。羽ばたき・ため・振り下ろし・落下は
//                   モデルのクリップ（Flap / Cruise / Windup / Throw / Fall / Float）で動かす。
//                   単位は「胴の半長 = 1」なので、enemyScale は (u, u, u)（既定 0.95）にする。
//     プリミティブ … modelPath が空のとき。本体（胴）はスポナーが作る球で、頭・くちばし・尾・翼を
//                   別エンティティとして生成し、毎フレーム姿勢を書き込む（エンジンの描画は Transform の
//                   親子を解決しないため、部位のワールド姿勢はこのスクリプトが自前で合成している）。
//
//   スクリプト間の通信は他の敵と同じくタグのみ：
//     羽根 → 自機 : pending_damage（同じフレームに複数当たっても 1 発ぶん）
//
//   依存：撃破・被弾時の羽毛の粒は OctopusEnemyScript.cpp の InkParticleScript を名前で使い回す。
//         自機（メインカメラ）の検索と進行方向・速度の推定は PlayerMotionTracker（OctopusEnemyScript と共通）。
// ============================================================================

namespace BirdDetail {

constexpr float kPi = 3.14159265f;
constexpr float kDeg = kPi / 180.0f;

constexpr float kNormalizeEpsilon = 1e-5f;      ///< これより短いベクトルは正規化せず fallback を返す
constexpr float kGimbalLockSin = 0.999999f;     ///< |sin(ピッチ)| がこれ以上ならジンバルロックとして扱う
constexpr float kMinScale = 0.05f;              ///< 大きさの基準に使うスケールの下限（0 で潰れないように）

// --- 羽毛の粒（SpawnFeatherPuff） ---
constexpr uint32_t kPuffRandomSeed = 20260928u; ///< 粒の散らばりの乱数シード（見た目だけなので固定）
constexpr int kPuffInkKind = 0;                 ///< InkParticleScript の種類（0 = 縮みながら薄れる飛沫）
constexpr float kPuffSpeedMin = 2.0f;           ///< 粒の初速の最小 (m/s)
constexpr float kPuffSpeedRange = 4.0f;         ///< 粒の初速のばらつき幅 (m/s)
constexpr float kPuffUpwardSpeed = 1.5f;        ///< 粒の初速に足す上向きの速さ (m/s)
constexpr float kPuffSizeMin = 0.5f;            ///< 粒の大きさの最小（size に対する倍率）
constexpr float kPuffSizeRange = 0.6f;          ///< 粒の大きさのばらつき幅（size に対する倍率）
constexpr float kPuffLifeMin = 0.8f;            ///< 粒の寿命の最小（秒）
constexpr float kPuffLifeRange = 0.7f;          ///< 粒の寿命のばらつき幅（秒）
constexpr float kPuffDrag = 4.0f;               ///< 粒の空気抵抗（墨より強めにしてふわっと漂わせる）
constexpr float kPuffGravity = 1.2f;            ///< 粒に掛かる重力（墨より弱め）

/// @brief ベクトルの長さを求める
/// @param v 対象のベクトル
/// @return v の長さ
inline float Len(const Chaso::Vector3 &v) { return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); }
/// @brief ベクトルの差 a - b を求める
/// @param a 引かれるベクトル
/// @param b 引くベクトル
/// @return a - b
inline Chaso::Vector3 Sub(const Chaso::Vector3 &a, const Chaso::Vector3 &b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
/// @brief ベクトルの和 a + b を求める
/// @param a 1 つ目のベクトル
/// @param b 2 つ目のベクトル
/// @return a + b
inline Chaso::Vector3 Add(const Chaso::Vector3 &a, const Chaso::Vector3 &b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
/// @brief ベクトルをスカラー倍する
/// @param a 対象のベクトル
/// @param s 倍率
/// @return a * s
inline Chaso::Vector3 Scale(const Chaso::Vector3 &a, float s) { return {a.x * s, a.y * s, a.z * s}; }
/// @brief ベクトルを正規化する
/// @param v 対象のベクトル
/// @param fallback 長さがほぼ 0 で正規化できないときに返す値
/// @return 正規化したベクトル（または fallback）
inline Chaso::Vector3 Normalize(const Chaso::Vector3 &v, const Chaso::Vector3 &fallback = {0.0f, 0.0f, 1.0f}) {
  const float l = Len(v);
  return (l > kNormalizeEpsilon) ? Chaso::Vector3{v.x / l, v.y / l, v.z / l} : fallback;
}

/// @brief 角度差を -π..π に丸める
/// @param a 角度 (rad)
/// @return -π..π に丸めた角度 (rad)
inline float WrapAngle(float a) {
  while (a > kPi) a -= 2.0f * kPi;
  while (a < -kPi) a += 2.0f * kPi;
  return a;
}

// ----------------------------------------------------------------------------
// 3x3 回転行列（エンジンと同じ「行ベクトル × 行列」の規約。v' = v * M）
//
//   エンジンの MakeAffineMatrix は R = Rx(rot.x) * Ry(rot.y) * Rz(rot.z) で、
//   Z が最後（ワールド軸）にかかる。鳥の「機首方位→ピッチ→ロール」をそのまま
//   rotation に入れるとロールがワールド Z 軸回りになってしまうので、
//   欲しい回転を行列で合成してから、エンジンの順序のオイラー角へ分解し直す。
// ----------------------------------------------------------------------------
/// @brief 3x3 回転行列（行ベクトル × 行列の規約）
struct Mat3 {
  float m[3][3];
};

/// @brief 行列の積 a * b を求める
/// @param a 左側の行列（行ベクトル規約なので先に適用される）
/// @param b 右側の行列
/// @return a * b
inline Mat3 Mul(const Mat3 &a, const Mat3 &b) {
  Mat3 r{};
  for (int i = 0; i < 3; ++i)
    for (int j = 0; j < 3; ++j)
      r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j];
  return r;
}
/// @brief X / Y / Z 軸まわりの回転行列を作る（RotX / RotY / RotZ 共通）
/// @param t 回転角 (rad)
/// @return 回転行列
/// @note Math.cpp の MakeRotateMatrix(X/Y/Z) と同じ並び
inline Mat3 RotX(float t) {
  const float c = std::cos(t), s = std::sin(t);
  return {{{1, 0, 0}, {0, c, s}, {0, -s, c}}};
}
inline Mat3 RotY(float t) {
  const float c = std::cos(t), s = std::sin(t);
  return {{{c, 0, -s}, {0, 1, 0}, {s, 0, c}}};
}
inline Mat3 RotZ(float t) {
  const float c = std::cos(t), s = std::sin(t);
  return {{{c, s, 0}, {-s, c, 0}, {0, 0, 1}}};
}
/// @brief 行ベクトル v を M で変換する（v * M）
/// @param v 変換するベクトル
/// @param M 変換行列
/// @return v * M
inline Chaso::Vector3 Apply(const Chaso::Vector3 &v, const Mat3 &M) {
  return {v.x * M.m[0][0] + v.y * M.m[1][0] + v.z * M.m[2][0],
          v.x * M.m[0][1] + v.y * M.m[1][1] + v.z * M.m[2][1],
          v.x * M.m[0][2] + v.y * M.m[1][2] + v.z * M.m[2][2]};
}
/// @brief M = Rx(a) * Ry(b) * Rz(c) となる (a, b, c) を返す（TransformComponent::rotation に入れる値）
/// @details 展開すると m02 = -sin b, m12 = sin a cos b, m22 = cos a cos b, m01 = sin c cos b, m00 = cos b cos c。
/// @param M 分解する回転行列
/// @return エンジンの回転順序でのオイラー角 (rad)
inline Chaso::Vector3 ToEngineEuler(const Mat3 &M) {
  const float sb = std::clamp(-M.m[0][2], -1.0f, 1.0f);
  const float b = std::asin(sb);
  // しきい値を 0.9999 にすると cos b ≈ 0.014 まで下の近似に落ち、姿勢が 0.02 ずれる（数値検証で確認）。
  // cos b ≈ 0.0014 までは通常の式で float 精度が足りるので、ぎりぎりまで通常の式を使う。
  if (std::fabs(sb) < kGimbalLockSin) {
    return {std::atan2(M.m[1][2], M.m[2][2]), b, std::atan2(M.m[0][1], M.m[0][0])};
  }
  // ジンバルロック（真上・真下を向いた）：c = 0 に寄せる。m10 = sin a sin b, m11 = cos a
  return {std::atan2(M.m[1][0] * sb, M.m[1][1]), b, 0.0f};
}
/// @brief 機首方位 yaw・機首上げ pitchUp・右翼上げ roll から姿勢行列を作る
/// @details ロール→ピッチ→ヨーの順に（機体の軸で）回す。+Z が機首、+X が右翼、+Y が背中。
///          Rx は正の角で機首が下がる向きなので pitchUp は符号を反転して渡す。
/// @param yaw 機首方位 (rad)
/// @param pitchUp 機首上げ角 (rad、正で上向き)
/// @param roll ロール角 (rad、正で右翼が上がる)
/// @return 機体の姿勢行列
inline Mat3 BodyMatrix(float yaw, float pitchUp, float roll) {
  return Mul(Mul(RotZ(roll), RotX(-pitchUp)), RotY(yaw));
}

/// @brief PrimitiveMesh の見た目を今の Transform に合わせる（生成直後の原点チラつき対策）
/// @param e 対象のエンティティ
inline void SyncPrimitive(Chaso::Entity &e) {
  auto *pm = e.GetComponent<Chaso::PrimitiveMeshComponent>();
  auto *tr = e.GetComponent<Chaso::TransformComponent>();
  if (!pm || !tr || pm->meshHandle < 0) return;
  if (auto *pmTr = Chaso::GetPrimitiveMeshTransformPtr(pm->meshHandle)) {
    pmTr->scale = tr->scale;
    pmTr->rotation = tr->rotation;
    pmTr->translation = tr->position;
  }
}

/// @brief PrimitiveMesh のマテリアル色を変更する
/// @param e 対象のエンティティ
/// @param c 設定する色（RGBA）
inline void SetPrimitiveColor(Chaso::Entity &e, const Chaso::Vector4 &c) {
  auto *pm = e.GetComponent<Chaso::PrimitiveMeshComponent>();
  if (!pm || pm->meshHandle < 0) return;
  if (auto *mat = Chaso::GetPrimitiveMeshMaterialPtr(pm->meshHandle)) mat->color = c;
}

/// @brief 色（4 成分ベクトル）を線形補間する
/// @param a t = 0 のときの値
/// @param b t = 1 のときの値
/// @param t 補間係数
/// @return 補間結果
inline Chaso::Vector4 Lerp4(const Chaso::Vector4 &a, const Chaso::Vector4 &b, float t) {
  return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t};
}

/// @brief 羽毛の粒を散らす（被弾・撃破・羽根の撃ち落とし）
/// @details 粒の動きは InkParticleScript（kind 0：縮みながら薄れる）を使い回す。
///          墨と違ってふわっと漂わせたいので、抵抗を強め・重力を弱めにする。
///          エンティティ名を "BirdPuff" にして、墨の粒（InkParticle）とは別のプールで回す。
/// @param scene 生成先のシーン
/// @param ctx 粒のスクリプトに渡すシーンコンテキスト（nullptr 可）
/// @param pos 散らす中心位置
/// @param count 粒の数
/// @param size 粒の基準の大きさ
/// @param color 粒の色（w は初期の不透明度）
inline void SpawnFeatherPuff(Chaso::Scene *scene, Chaso::SceneContext *ctx, const Chaso::Vector3 &pos, int count, float size,
                             const Chaso::Vector4 &color) {
  if (!scene || count <= 0) return;
  static std::mt19937 rng{kPuffRandomSeed}; // 見た目だけなので固定シードで十分
  std::uniform_real_distribution<float> U(0.0f, 1.0f);

  // "Effects" フォルダと、再利用できる非アクティブな "BirdPuff" を必要数まで集める
  uint64_t folder = 0;
  std::vector<std::shared_ptr<Chaso::Entity>> pool;
  for (const auto &e : scene->GetEntities()) {
    if (!e) continue;
    if (folder == 0 && e->IsFolder() && e->GetName() == "Effects") folder = e->Guid();
    if (!e->IsActive() && !e->IsPendingDestroy() && e->GetName() == "BirdPuff" &&
        static_cast<int>(pool.size()) < count) {
      pool.push_back(e);
    }
  }
  if (folder == 0) {
    auto f = scene->CreateEntity("Effects");
    f->SetIsFolder(true);
    folder = f->Guid();
  }

  auto toTag = [](float v) { return TagCodec::ToMilli(v); };
  for (int i = 0; i < count; ++i) {
    // 球面上に一様に散らす（上向きを少し強めに）
    const float z = U(rng) * 2.0f - 1.0f;
    const float a = U(rng) * 2.0f * kPi;
    const float r = std::sqrt((std::max)(0.0f, 1.0f - z * z));
    const float sp = kPuffSpeedMin + U(rng) * kPuffSpeedRange;
    const Chaso::Vector3 vel = {std::cos(a) * r * sp, z * sp + kPuffUpwardSpeed, std::sin(a) * r * sp};
    const float s = size * (kPuffSizeMin + U(rng) * kPuffSizeRange);
    const float life = kPuffLifeMin + U(rng) * kPuffLifeRange;

    // プールに残りがあれば使い回し、足りない分だけ新規に作る
    std::shared_ptr<Chaso::Entity> e;
    const bool isNew = (i >= static_cast<int>(pool.size()));
    if (!isNew) {
      e = pool[static_cast<size_t>(i)];
      e->SetActive(true);
      e->SetTag("reused", 1);
    } else {
      e = scene->CreateEntity("BirdPuff");
      if (!e) continue;
    }
    e->SetParentGuid(folder);

    auto *tr = e->GetComponent<Chaso::TransformComponent>();
    if (!tr) tr = &e->AddComponent<Chaso::TransformComponent>();
    tr->position = pos;
    tr->scale = {s, s, s};

    auto *pm = e->GetComponent<Chaso::PrimitiveMeshComponent>();
    if (!pm) {
      pm = &e->AddComponent<Chaso::PrimitiveMeshComponent>();
      pm->type = Chaso::PrimitiveType::Sphere;
    }
    pm->color = color;

    // InkParticleScript へ動きのパラメータをタグで渡す（タグは int なので 1000 倍の固定小数）
    e->SetTag("no_shadow", 1);
    e->SetTag("ink_kind", kPuffInkKind);
    e->SetTag("ink_vx", toTag(vel.x));
    e->SetTag("ink_vy", toTag(vel.y));
    e->SetTag("ink_vz", toTag(vel.z));
    e->SetTag("ink_s0", toTag(s));
    e->SetTag("ink_s1", toTag(s));
    e->SetTag("ink_life", toTag(life));
    e->SetTag("ink_a0", toTag(color.w));
    e->SetTag("ink_drag", toTag(kPuffDrag));
    e->SetTag("ink_grav", toTag(kPuffGravity));

    auto *nsc = e->GetComponent<Chaso::NativeScriptComponent>();
    if (!nsc) {
      nsc = &e->AddComponent<Chaso::NativeScriptComponent>();
      nsc->AddScript("InkParticleScript");
      nsc->SetScene(scene);
      if (ctx) nsc->SetSceneContext(ctx);
    }
    if (isNew) scene->InitDynamicEntityRuntime(*e);

    if (pm->meshHandle >= 0) {
      if (auto *mat = Chaso::GetPrimitiveMeshMaterialPtr(pm->meshHandle)) {
        mat->color = color; // 使い回しの粒は前回の透明度が残っている
        mat->shininess = 0.0f;
        mat->environmentCoefficient = 0.0f;
      }
      SyncPrimitive(*e);
    }
  }
}

} // namespace BirdDetail

// ============================================================================
// 羽根（鳥が放つ弾）
// ============================================================================

/// @brief 鳥が放つ羽根。まっすぐ飛び、自機に届いたら HP を削る。撃ち落とせる
/// @details WaterBullet（EnemyBullet）を使わないのは、あちらは重力が掛かる・向きを持たない・
///          水面 y=0 固定で消えるため。羽根は「軸を進行方向へ向けて、くるくる回りながら直進」させたい。
///          撃ち落とし判定は InkBlobScript と同じく自前で持つ（is_enemy を付けると HP バーや敵数に混ざる）。
///          パラメータは生成時に pendingData（Deserialize）で受け取るだけなので、すべて private にしている。
class FeatherScript : public Chaso::ScriptableEntity {
protected:
  /// @brief 羽根のパラメータを JSON へ書き出す
  /// @return 速度・寿命・判定半径・ダメージ・回転速度・水面高さ・向きを格納した json
  nlohmann::json Serialize() override {
    return {
        {"speed", speed_},
        {"lifetime", lifetime_},
        {"hitRadius", hitRadius_},
        {"shootRadius", shootRadius_},
        {"damage", damage_},
        {"spinSpeed", spinSpeed_},
        {"waterY", waterY_},
        {"dir", {direction_.x, direction_.y, direction_.z}},
    };
  }

  /// @brief JSON から羽根のパラメータを読み込む（含まれる項目だけ上書きする）
  /// @param j 読み込み元の json（鳥が発射時に pendingData として渡す）
  void Deserialize(const nlohmann::json &j) override {
    auto f = [&](const char *k, float &o) { if (j.contains(k) && j[k].is_number()) o = j[k].get<float>(); };
    f("speed", speed_);
    f("lifetime", lifetime_);
    f("hitRadius", hitRadius_);
    f("shootRadius", shootRadius_);
    f("spinSpeed", spinSpeed_);
    f("waterY", waterY_);
    if (j.contains("damage") && j["damage"].is_number()) damage_ = j["damage"].get<int>();
    if (j.contains("dir") && j["dir"].is_array() && j["dir"].size() == 3) {
      direction_ = {j["dir"][0].get<float>(), j["dir"][1].get<float>(), j["dir"][2].get<float>()};
    }
  }

  /// @brief 進行方向を正規化し、基準スケールを保存して初期の向きを付ける
  void OnCreate() override {
    direction_ = BirdDetail::Normalize(direction_);
    elapsed_ = 0.0f;
    bombSerial_ = PlayerActions::BombSerial(); // これより後に大墨を撃たれたら消える
    if (auto *tr = GetComponent<Chaso::TransformComponent>()) {
      baseScale_ = tr->scale;
      ApplyOrientation(*tr);
    }
  }

  /// @brief 直進させ、自機への命中・水面への落下・自機の弾による撃ち落としを判定する
  /// @param dt 前フレームからの経過秒数
  void OnUpdate(float dt) override {
    if (done_ || dt <= 0.0f) return;
    auto *tr = GetComponent<Chaso::TransformComponent>();
    Chaso::Scene *scene = GetScene();
    if (!tr || !scene) return;

    elapsed_ += dt;
    if (elapsed_ >= lifetime_) { Finish(); return; }

    // 自機の大墨に飲まれた：羽根を散らして消える
    if (PlayerActions::BombSerial() != bombSerial_) {
      BirdDetail::SpawnFeatherPuff(scene, GetSceneContext(), tr->position, kPuffCount,
                                   (std::max)(baseScale_.x, BirdDetail::kMinScale) * kPuffSizeRatio, kBombPuffColor);
      Finish();
      return;
    }

    // 自機（カメラ）を取得する。キャッシュが無効になったときだけ探し直す
    std::shared_ptr<Chaso::Entity> cam = target_.lock();
    if (!cam || cam->IsPendingDestroy() || !cam->IsActive()) {
      cam = PlayerMotionTracker::FindPlayerCamera(scene);
      target_ = cam;
    }

    const Chaso::Vector3 from = tr->position;
    tr->position = BirdDetail::Add(tr->position, BirdDetail::Scale(direction_, speed_ * dt));
    const Chaso::Vector3 to = tr->position;
    ApplyOrientation(*tr);

    // --- 命中：このフレームの移動線分と自機の距離で見る（速いのですり抜け防止） ---
    if (cam) {
      if (auto *camTr = cam->GetComponent<Chaso::TransformComponent>()) {
        if (SegmentPointDistSq(from, to, camTr->position) <= hitRadius_ * hitRadius_) {
          // 扇状に撃つので同じフレームに 2 枚当たることがある。足し算にすると 1 回で 2 削れて
          // 理不尽なので、そのフレームの被ダメージは「一番大きい 1 発」にそろえる。
          const int cur = cam->GetTagInt("pending_damage", 0);
          cam->SetTag("pending_damage", (std::max)(cur, damage_));
          Chaso::Log::Print("[FeatherScript] Feather hit the player!");
          Finish();
          return;
        }
      }
    }

    // --- 水面に落ちたら消える ---
    if (to.y < waterY_) { Finish(); return; }

    // --- 撃ち落とし：自機の弾が近くを通れば両方消す ---
    for (const auto &e : scene->GetEntities()) {
      if (!e || !e->IsActive() || e->IsPendingDestroy()) continue;
      if (e->GetName() != "PlayerBullet") continue;
      auto *btr = e->GetComponent<Chaso::TransformComponent>();
      if (!btr) continue;
      if (SegmentPointDistSq(from, to, btr->position) > shootRadius_ * shootRadius_) continue;
      e->SetActive(false); // 自機の弾はプール運用（再利用時に reused で初期化される）
      if (cam) cam->SetTag("score_add", cam->GetTagInt("score_add", 0) + 1);
      // 弾き返し：撃った鳥へ自機が墨弾を返す（RailShooterController が受け取る）
      if (Chaso::Entity *self = GetEntity()) PlayerActions::PushDeflect(tr->position, PlayerActions::GetOwner(*self));
      BirdDetail::SpawnFeatherPuff(scene, GetSceneContext(), tr->position, kPuffCount,
                                   (std::max)(baseScale_.x, BirdDetail::kMinScale) * kPuffSizeRatio, kShotDownPuffColor);
      Finish();
      return;
    }
  }

private:
  /// @brief 線分 ab と点 p の最短距離の 2 乗を求める
  /// @param a 線分の始点
  /// @param b 線分の終点
  /// @param p 点
  /// @return 最短距離の 2 乗
  static float SegmentPointDistSq(const Chaso::Vector3 &a, const Chaso::Vector3 &b, const Chaso::Vector3 &p) {
    const Chaso::Vector3 ab = BirdDetail::Sub(b, a);
    const float l2 = ab.x * ab.x + ab.y * ab.y + ab.z * ab.z;
    float t = 0.0f;
    if (l2 > kSegmentEpsilonSq) {
      t = ((p.x - a.x) * ab.x + (p.y - a.y) * ab.y + (p.z - a.z) * ab.z) / l2;
      t = std::clamp(t, 0.0f, 1.0f);
    }
    const Chaso::Vector3 d = BirdDetail::Sub(p, BirdDetail::Add(a, BirdDetail::Scale(ab, t)));
    return d.x * d.x + d.y * d.y + d.z * d.z;
  }

  /// @brief 羽根の軸（ローカル +Z）を進行方向へ向け、軸まわりに回す
  /// @param tr 書き込み先の Transform
  void ApplyOrientation(Chaso::TransformComponent &tr) {
    const float yaw = std::atan2(direction_.x, direction_.z);
    const float horiz = std::sqrt(direction_.x * direction_.x + direction_.z * direction_.z);
    const float pitchUp = std::atan2(direction_.y, horiz);
    tr.rotation = BirdDetail::ToEngineEuler(BirdDetail::BodyMatrix(yaw, pitchUp, elapsed_ * spinSpeed_));
    // ひらひら（幅だけ脈打たせる）
    const float wob = 1.0f + kWobbleAmount * std::sin(elapsed_ * kWobbleFreq);
    tr.scale = {baseScale_.x * wob, baseScale_.y, baseScale_.z};
  }

  /// @brief 羽根を終了させて自身を破棄する（以降の更新は行わない）
  void Finish() {
    done_ = true;
    if (Chaso::Entity *self = GetEntity()) self->Destroy();
  }

  static constexpr float kSegmentEpsilonSq = 1e-8f; ///< 移動線分の長さの 2 乗がこれ以下なら点として扱う
  static constexpr float kWobbleAmount = 0.25f;     ///< ひらひらで幅が脈打つ量（基準の幅に対する割合）
  static constexpr float kWobbleFreq = 22.0f;       ///< ひらひらの速さ (rad/s)
  static constexpr int kPuffCount = 4;              ///< 消えるときに散らす羽毛の粒の数
  static constexpr float kPuffSizeRatio = 0.8f;     ///< 羽毛の粒の大きさ（羽根の幅に対する倍率）
  static constexpr Chaso::Vector4 kBombPuffColor = {0.2f, 0.2f, 0.22f, 0.9f};      ///< 大墨に飲まれたときの粒の色（墨色）
  static constexpr Chaso::Vector4 kShotDownPuffColor = {0.95f, 0.95f, 0.92f, 0.9f}; ///< 撃ち落とされたときの粒の色（羽根の白）

  float speed_ = 20.0f;       ///< 飛ぶ速さ (m/s)
  float lifetime_ = 4.0f;     ///< 何秒で消えるか
  float hitRadius_ = 1.3f;    ///< 自機（カメラ）にこの距離まで来たら命中
  float shootRadius_ = 1.1f;  ///< 自機の弾がこの距離まで来たら撃ち落とされる
  int damage_ = 1;            ///< 命中時のダメージ
  float spinSpeed_ = 14.0f;   ///< 軸まわりの回転 (rad/s)
  float waterY_ = 0.0f;       ///< これより下へ行ったら消える（水面）
  Chaso::Vector3 direction_ = {0.0f, 0.0f, 1.0f}; ///< 進行方向（OnCreate で正規化する）
  uint32_t bombSerial_ = 0;   ///< 生まれたときの大墨の通し番号（変わったら消える）

  std::weak_ptr<Chaso::Entity> target_;
  Chaso::Vector3 baseScale_ = {0.1f, 0.03f, 0.45f};
  float elapsed_ = 0.0f;
  bool done_ = false;
};

REGISTER_SCRIPT(FeatherScript)

// ============================================================================
// 鳥の部位（プリミティブで代用するときの頭・くちばし・尾・翼）
//
//   以前は enum class PartKind { Head, Beak, Tail, WingInner, WingOuter } を Part 構造体に持たせ、
//   UpdateParts の switch と Place の三項演算子で「部位の種類ごとの姿勢の付け方・大きさの換算」を分岐していた。
//   部位の種類が増えるたびに複数の switch を直す必要があったため、
//   「部位 1 種類 = クラス 1 つ」にして、姿勢の付け方を仮想関数 Pose / PoseJoint で差し替える形にした（ポリモーフィズム）。
//   どのクラスを作るかは BuildParts の仕様表に生成関数（MakeBirdPart<T>）として書く（Factory Method）。
// ============================================================================

namespace BirdDetail {

/// @brief 部位の姿勢を合成するときに使う値（UpdateParts が毎フレーム作り、各部位に渡す）
struct PartPoseContext {
  Chaso::Vector3 bodyPos;  ///< 胴（自身）のワールド位置
  Mat3 body;            ///< 胴の姿勢行列
  float u;              ///< 大きさの基準（胴の z スケール）
  float innerAngle;     ///< 内側の翼の羽ばたき角 (rad)
  float outerAngle;     ///< 外側の翼の、内側に対する曲げ角 (rad)
  float windupAmount;   ///< ためで翼を振り上げている度合い 0..1（尾の角度に使う）
  Chaso::Vector3 elbow[2]; ///< 翼の付け根（内側の翼の外端＝外側の翼の付け根）。[0]=右 / [1]=左。内側の翼が書き、外側の翼が読む
};

/// @brief 部位 1 つを作るときの初期値（生成したエンティティと、胴基準の大きさ・位置・色）
struct BirdPartInit {
  std::weak_ptr<Chaso::Entity> entity; ///< 部位のエンティティ
  float side;                   ///< 翼の左右（+1 右 / -1 左）。翼以外は 0
  Chaso::Vector3 size;             ///< 胴の長さ u を 1 とした大きさ
  Chaso::Vector3 offset;           ///< 胴の中心からの位置（u 単位・胴のローカル）
  Chaso::Vector4 color;            ///< 部位の元の色（フラッシュ・明滅から戻すときに使う）
};

/// @brief 鳥の部位の基底クラス。色の操作は共通、姿勢の付け方は派生クラスが決める
class BirdPart {
public:
  /// @brief 初期値から部位を作る
  /// @param init 生成したエンティティと、大きさ・位置・色
  explicit BirdPart(const BirdPartInit &init)
      : entity_(init.entity), side_(init.side), size_(init.size), offset_(init.offset), color_(init.color) {}
  virtual ~BirdPart() = default;

  /// @brief 1 パス目：他の部位の基準になる関節位置を決める部位だけが上書きする（内側の翼）
  /// @param ctx 姿勢の合成に使う値（elbow を書き込む）
  virtual void PoseJoint(PartPoseContext &ctx) const { (void)ctx; }

  /// @brief 2 パス目：関節位置が決まったあとで、自分の姿勢を書き込む
  /// @param ctx 姿勢の合成に使う値
  virtual void Pose(const PartPoseContext &ctx) const { (void)ctx; }

  /// @brief 部位の色を変える
  /// @param c 設定する色（RGBA）
  void SetColor(const Chaso::Vector4 &c) const {
    if (auto e = entity_.lock()) SetPrimitiveColor(*e, c);
  }

  /// @brief 部位の色を元の色に戻す
  void RestoreColor() const { SetColor(color_); }

  /// @brief 部位の色を元の色から tint へ amount だけ寄せる
  /// @param tint 寄せる先の色
  /// @param amount 寄せる度合い（0..1）
  void Tint(const Chaso::Vector4 &tint, float amount) const {
    if (auto e = entity_.lock()) SetPrimitiveColor(*e, Lerp4(color_, tint, amount));
  }

  /// @brief 部位のエンティティを破棄する
  void DestroyEntity() const {
    if (auto e = entity_.lock()) e->Destroy();
  }

protected:
  /// @brief size からワールドの scale への換算係数
  /// @return 箱（一辺 1 で生成）は 1、球（半径 1 で生成）は派生クラスが 0.5 を返す
  virtual float ShapeScale() const { return 1.0f; }

  /// @brief 部位エンティティにワールド位置・回転・大きさを書き込む
  /// @param worldPos 部位中心のワールド位置
  /// @param rot 部位のワールド回転行列
  /// @param u 大きさの基準（胴の z スケール）
  void Place(const Chaso::Vector3 &worldPos, const Mat3 &rot, float u) const {
    auto e = entity_.lock();
    if (!e) return;
    auto *tr = e->GetComponent<Chaso::TransformComponent>();
    if (!tr) return;
    tr->position = worldPos;
    tr->rotation = ToEngineEuler(rot);
    const float k = ShapeScale();
    tr->scale = {size_.x * u * k, size_.y * u * k, size_.z * u * k};
  }

  /// @brief 翼の左右
  /// @return +1 右 / -1 左（翼以外は 0）
  float Side() const { return side_; }

  /// @brief 左右の添字（PartPoseContext::elbow 用）
  /// @return 右なら 0、左なら 1
  int SideIndex() const { return (side_ > 0.0f) ? 0 : 1; }

  /// @brief 胴の長さ u を 1 とした大きさ
  /// @return 大きさ
  const Chaso::Vector3 &Size() const { return size_; }

  /// @brief 胴の中心からの位置（u 単位・胴のローカル）
  /// @return 位置
  const Chaso::Vector3 &Offset() const { return offset_; }

private:
  std::weak_ptr<Chaso::Entity> entity_; ///< 部位のエンティティ
  float side_;                   ///< 翼の左右（+1 右 / -1 左）。翼以外は 0
  Chaso::Vector3 size_;             ///< 胴の長さ u を 1 とした大きさ
  Chaso::Vector3 offset_;           ///< 胴の中心からの位置
  Chaso::Vector4 color_;            ///< 部位の元の色
};

/// @brief 頭まわりの部位（頭・くちばし）。胴にそのまま固定された球
class BirdHeadPart final : public BirdPart {
public:
  using BirdPart::BirdPart;

  /// @brief 胴の姿勢のまま、胴に対する位置へ置く
  /// @param ctx 姿勢の合成に使う値
  void Pose(const PartPoseContext &ctx) const override {
    Place(BirdDetail::Add(ctx.bodyPos, Apply(Scale(Offset(), ctx.u), ctx.body)), ctx.body, ctx.u);
  }

protected:
  /// @brief 球は半径 1 で生成されるので size の半分にする
  /// @return 0.5
  float ShapeScale() const override { return 0.5f; }
};

/// @brief 尾。ためで機首を上げると後ろ端が下がる（ブレーキ）
class BirdTailPart final : public BirdPart {
public:
  using BirdPart::BirdPart;

  /// @brief ためる度合いに応じて傾けて置く
  /// @param ctx 姿勢の合成に使う値
  void Pose(const PartPoseContext &ctx) const override {
    // 尾は機首上げ時に後ろ端が下がる（ブレーキ）。RotX は正の角で前が下がる＝後ろが上がる向きなので負にする
    const Mat3 local = RotX(-kBaseTilt - kWindupTilt * ctx.windupAmount);
    const Chaso::Vector3 center = Scale(Offset(), ctx.u);
    Place(BirdDetail::Add(ctx.bodyPos, Apply(center, ctx.body)), Mul(local, ctx.body), ctx.u);
  }

private:
  static constexpr float kBaseTilt = 0.1f;   ///< 普段の尾の下がり角 (rad)
  static constexpr float kWindupTilt = 0.4f; ///< ためきったときに追加で下げる角 (rad)
};

/// @brief 内側の翼。羽ばたき角で付け根まわりに回り、外端（肘）の位置を外側の翼へ渡す
class BirdInnerWingPart final : public BirdPart {
public:
  using BirdPart::BirdPart;

  /// @brief 羽ばたき角で回して置き、外端の位置を ctx.elbow に書く
  /// @param ctx 姿勢の合成に使う値
  void PoseJoint(PartPoseContext &ctx) const override {
    const int si = SideIndex();
    // 羽ばたき：胴の前後軸（Z）まわり。右翼は +角で先が上がり、左翼は符号が逆
    const Mat3 local = RotZ(Side() * ctx.innerAngle);
    const Mat3 innerRot = Mul(local, ctx.body);
    const Chaso::Vector3 shoulder = Scale(Offset(), ctx.u);
    const Chaso::Vector3 halfSpan = Apply({Side() * Size().x * ctx.u * 0.5f, 0.0f, 0.0f}, local);
    const Chaso::Vector3 center = BirdDetail::Add(shoulder, halfSpan);
    ctx.elbow[si] = BirdDetail::Add(center, halfSpan);
    Place(BirdDetail::Add(ctx.bodyPos, Apply(center, ctx.body)), innerRot, ctx.u);
  }
};

/// @brief 外側の翼。内側の翼の外端から、さらに曲がって（少し遅れて）付いてくる
class BirdOuterWingPart final : public BirdPart {
public:
  using BirdPart::BirdPart;

  /// @brief 内側の翼の外端を基準に置く
  /// @param ctx 姿勢の合成に使う値（elbow は内側の翼が書いたもの）
  void Pose(const PartPoseContext &ctx) const override {
    const int si = SideIndex();
    // 外側の翼は内側に対してさらに曲がる（少し遅れて付いてくる）
    const Mat3 innerLocal = RotZ(Side() * ctx.innerAngle);
    const Mat3 local = Mul(RotZ(Side() * ctx.outerAngle), innerLocal);
    const Chaso::Vector3 halfSpan = Apply({Side() * Size().x * ctx.u * 0.5f, 0.0f, 0.0f}, local);
    const Chaso::Vector3 center = BirdDetail::Add(BirdDetail::Add(ctx.elbow[si], halfSpan), Scale(Offset(), ctx.u));
    Place(BirdDetail::Add(ctx.bodyPos, Apply(center, ctx.body)), Mul(local, ctx.body), ctx.u);
  }
};

/// @brief 部位の形（BuildParts の仕様表で使う）
/// @details size は「直径（球）／辺の長さ（箱）」、offset は胴の中心からの位置。どちらも胴の半長 u を 1 とする。
struct BirdPartShape {
  Chaso::Vector3 size;   ///< 大きさ
  Chaso::Vector3 offset; ///< 胴の中心からの位置（胴のローカル）
};
constexpr BirdPartShape kHeadShape = {{0.55f, 0.55f, 0.6f}, {0.0f, 0.25f, 0.95f}};      ///< 頭（球）
constexpr BirdPartShape kBeakShape = {{0.12f, 0.1f, 0.4f}, {0.0f, 0.2f, 1.35f}};        ///< くちばし（球）
constexpr BirdPartShape kTailShape = {{0.7f, 0.06f, 0.7f}, {0.0f, 0.08f, -1.05f}};      ///< 尾（箱）
constexpr BirdPartShape kInnerWingShape = {{1.35f, 0.08f, 0.9f}, {0.3f, 0.18f, 0.1f}};  ///< 内側の翼（箱。位置は右翼の付け根、左翼は x を反転）
constexpr BirdPartShape kOuterWingShape = {{1.25f, 0.06f, 0.6f}, {0.0f, 0.0f, -0.12f}}; ///< 外側の翼（箱。位置は内側の翼の外端からのずれ）

/// @brief 部位クラス T を作る生成関数（BuildParts の仕様表に関数ポインタとして並べる）
/// @tparam T BirdPart の派生クラス
/// @param init 生成したエンティティと、大きさ・位置・色
/// @return 作った部位
/// @details Factory Method。仕様表に「どのクラスで作るか」を書けるので、種類の enum も switch も要らない。
template <class T>
std::unique_ptr<BirdPart> MakeBirdPart(const BirdPartInit &init) {
  return std::make_unique<T>(init);
}

} // namespace BirdDetail

// ============================================================================
// 鳥本体
// ============================================================================

/// @brief 鳥の敵。自機の前方上空に陣取り、ためてから羽根を扇状に放つ
/// @details 状態遷移・飛行（arrive 操舵）・姿勢と羽ばたき・部位エンティティの姿勢合成・撃破後の落下を担う。
///
///          行動は State パターン（StateMachine.h）で組んでいる：
///            Wait（待機）→ Approach（接近）→ Windup（ため）→ Throw（投擲）→ Recover（立て直し）→ Approach …
///          以前は enum BirdState + switch で、OnUpdate・UpdateAttitude・UpdateModelClip・TakeDamage の
///          4 か所が状態を判定して分岐していた。状態 1 つ = クラス 1 つに分け、
///            - 行動と次の状態の決定 … 各状態の OnUpdate（machine.ChangeState<次>()）
///            - 自機の方を向くか   … FacesPlayer()
///            - モデルのクリップ   … PlayModelClip()
///            - 撃たれたときの反応 … OnHit()
///          を状態クラスの仮想関数にした（本体は状態の種類を判定しない）。
///          Windup と Throw は「ため中」という共通の性質（自機を向く・撃たれるとひるむ）を持つので、
///          ChargingState を間に挟んで共有している（is-a：ため中の状態）。
///
///          生存中／撃破後の振り分け・被弾フラッシュは基底（DamageableScript の Template Method）が行い、
///          このクラスは OnUpdateAlive / OnUpdateDefeated / OnDamaged / OnEnemyDefeated だけを上書きする。
class BirdEnemyScript : public EnemyBaseScript {
public:
  /// @brief インスペクタに状態表示・各パラメータの編集欄・即時投擲ボタンを表示する
  void OnImGui() override {
    EnemyBaseScript::OnImGui();
#if RC_ENABLE_IMGUI
    ImGui::Text("State: %s  speed %.1f  parts %zu", fsm_.CurrentName(), BirdDetail::Len(velocity_), parts_.size());
#endif
    TuningTable::Draw(TuningFields_(), "BirdEnemyScript");
    TuningTable::Draw(ParamFields_(), "BirdEnemyScript Motion");
#if RC_ENABLE_IMGUI
    ImGui::Checkbox("Swap Side After Fire##Bird", &swapSideAfterFire_);
    ImGui::DragInt("Feather Count##Bird", &featherCount_, 1, 1, kMaxFeatherCount);
    ImGui::DragInt("Feather Damage##Bird", &featherDamage_, 1, 0, kMaxFeatherDamage);
    if (ImGui::Button("Throw Now##Bird")) {
      if (auto *tr = GetComponent<Chaso::TransformComponent>()) {
        if (auto cam = PlayerMotionTracker::FindPlayerCamera(GetScene())) {
          if (auto *camTr = cam->GetComponent<Chaso::TransformComponent>()) ThrowFeathers(GetScene(), *tr, camTr->position);
        }
      }
    }
#endif
  }

protected:
  /// @brief 基底の体力に加えて、鳥のパラメータを JSON へ書き出す
  /// @details float の調整値は TuningFields_() / ParamFields_() の表から書き出す（既存のキー名は以前と同じ）。
  /// @return 全パラメータを格納した json
  nlohmann::json Serialize() override {
    nlohmann::json j = EnemyBaseScript::Serialize();
    TuningTable::Save(j, TuningFields_());
    TuningTable::Save(j, ParamFields_());
    auto c4 = [](const Chaso::Vector4 &c) { return nlohmann::json::array({c.x, c.y, c.z, c.w}); };
    j["swapSideAfterFire"] = swapSideAfterFire_;
    j["featherCount"] = featherCount_;
    j["featherDamage"] = featherDamage_;
    j["featherColor"] = c4(featherColor_);
    j["wingColor"] = c4(wingColor_);
    j["wingTipColor"] = c4(wingTipColor_);
    j["headColor"] = c4(headColor_);
    j["beakColor"] = c4(beakColor_);
    j["windupColor"] = c4(windupColor_);
    return j;
  }

  /// @brief JSON から基底の体力と鳥のパラメータを読み込む（含まれる項目だけ上書きする）
  /// @param j 読み込み元の json
  void Deserialize(const nlohmann::json &j) override {
    EnemyBaseScript::Deserialize(j);
    TuningTable::Load(j, TuningFields_());
    TuningTable::Load(j, ParamFields_());
    auto i = [&](const char *k, int &o) { if (j.contains(k) && j[k].is_number()) o = j[k].get<int>(); };
    auto c4 = [&](const char *k, Chaso::Vector4 &o) {
      if (j.contains(k) && j[k].is_array() && j[k].size() == 4) {
        o = {j[k][0].get<float>(), j[k][1].get<float>(), j[k][2].get<float>(), j[k][3].get<float>()};
      }
    };
    if (j.contains("swapSideAfterFire") && j["swapSideAfterFire"].is_boolean()) {
      swapSideAfterFire_ = j["swapSideAfterFire"].get<bool>();
    }
    i("featherCount", featherCount_);
    i("featherDamage", featherDamage_);
    c4("featherColor", featherColor_);
    c4("wingColor", wingColor_);
    c4("wingTipColor", wingTipColor_);
    c4("headColor", headColor_);
    c4("beakColor", beakColor_);
    c4("windupColor", windupColor_);
  }

  /// @brief 鳥としての既定値（HP・撃破演出時間・泡なし）を設定し、陣取る側と羽ばたきの位相を決める
  /// @note 初期状態（WaitState）を入れるため、状態クラスの定義より後（クラス定義の外）で定義する。
  void OnCreate() override;

  /// @brief 生成した部位エンティティをまとめて破棄する
  void OnDestroy() override {
    for (const auto &p : parts_) p->DestroyEntity();
    parts_.clear();
  }

  /// @brief 状態ごとの行動、姿勢・羽ばたきの更新、部位の姿勢書き込みを行う
  /// @param dt 前フレームからの経過秒数
  void OnUpdateAlive(float dt) override {
    Chaso::TransformComponent *tr = BeginFrame(dt);
    if (!tr) return;
    Chaso::Scene *scene = GetScene();

    // 自機（カメラ）を取得する。探し直したときの速度推定のやり直しは PlayerMotionTracker が行う
    const Chaso::TransformComponent *camTr = player_.AcquirePlayer(scene);
    if (!camTr) { UpdateParts(tr->position); return; }

    // 自機の進行方向と速度（OctopusEnemyScript と同じ取り方）
    player_.Update(*camTr, dt);
    const Chaso::Vector3 &camFwd = player_.Forward();
    const Chaso::Vector3 camRight = player_.Right();

    const Chaso::Vector3 toCam = BirdDetail::Sub(camTr->position, tr->position);
    const float dist = BirdDetail::Len(toCam);
    const float horizDist = std::sqrt(toCam.x * toCam.x + toCam.z * toCam.z);
    // 自機から見て前方にいるか（XZ）
    const float frontDot = (horizDist > kMinDistance) ? (-(toCam.x * camFwd.x + toCam.z * camFwd.z) / horizDist) : 0.0f;
    const bool inFront = frontDot > p_.frontDotThreshold;

    // 陣取る位置：自機の前方・横・上空。ゆっくり左右に流れ、上下にうねる
    const float sway = std::sin(time_ * p_.homeSwayFreq) * p_.homeSwayAmp;
    const float baseY = (hasWater_ ? waterY_ : camTr->position.y) + flyHeight_;
    Chaso::Vector3 home = {
        camTr->position.x + camFwd.x * preferredDistance_ + camRight.x * (sideSign_ * sideOffset_ + sway),
        baseY + std::sin(time_ * p_.homeBobFreq) * p_.homeBobAmp,
        camTr->position.z + camFwd.z * preferredDistance_ + camRight.z * (sideSign_ * sideOffset_ + sway)};
    home.y = (std::min)(home.y, ceilingY_ - p_.homeCeilingMargin);

    // 状態クラスが読む今フレームの状況をまとめてから、現在の状態を 1 フレーム進める
    frame_.tr = tr;
    frame_.scene = scene;
    frame_.camTr = camTr;
    frame_.camRight = camRight;
    frame_.toCam = toCam;
    frame_.dist = dist;
    frame_.inFront = inFront;
    frame_.home = home;
    windupAmount_ = 0.0f; // ため・振り下ろしの度合いは、その状態のときだけ状態クラスが書く
    throwAmount_ = 0.0f;
    fsm_.Update(*this, dt);

    UpdateAttitude(toCam, dt);
    UpdateFlap(dt);
    UpdateParts(tr->position);
    UpdateModelClip();
  }

  /// @brief 撃破後：翼が止まって錐もみしながら落ち、水面に落ちたらゆっくり沈む
  /// @param dt 前フレームからの経過秒数
  void OnUpdateDefeated(float dt) override {
    Chaso::TransformComponent *tr = BeginFrame(dt);
    if (!tr) return;
    UpdateDeath(tr, dt);
    UpdateParts(tr->position);
    PlayDefeatedClip(tr);
  }

  /// @brief 被弾のたびに羽毛を散らし、撃たれたときの反応を現在の状態クラスに任せる（ため中ならひるむ）
  /// @param damage 受けたダメージ量
  /// @note 状態クラスの関数を呼ぶため、状態クラスの定義より後（クラス定義の外）で定義する。
  void OnDamaged(int damage) override;

  /// @brief 撃ち落とされた瞬間：翼が止まり、錐もみしながら落ちる準備をする
  void OnEnemyDefeated() override {
    deathSpin_ = (sideSign_ > 0.0f) ? p_.deathSpinSpeed : -p_.deathSpinSpeed;
    if (GetFlashTimer() <= 0.0f) TintAll(windupColor_, 0.0f);
  }

private:
  // ------------------------------------------------------------------
  // 状態（State パターン）。定義はクラス定義の後ろ
  // ------------------------------------------------------------------
  using Machine = StateMachine<BirdEnemyScript>; ///< 鳥用のステートマシン
  class StateBase;      ///< 鳥の状態の共通基底（向き・クリップ・被弾時の反応を足したもの）
  class ChargingState;  ///< ため中の状態の共通基底（Windup / Throw）
  class WaitState;      ///< 待機：生成地点の上空を旋回して待つ
  class ApproachState;  ///< 接近：陣取る位置へ飛び、撃てるならために入る
  class WindupState;    ///< ため：ホバリングしながら翼を振り上げる
  class ThrowState;     ///< 投擲：翼を振り下ろし、羽根を放つ
  class RecoverState;   ///< 立て直し：陣取る位置へ戻りながら一定時間待つ

  /// @brief 生存中の 1 フレームぶんの状況（OnUpdateAlive が計算し、状態クラスが読む）
  struct FrameInfo {
    Chaso::TransformComponent *tr = nullptr;            ///< 自身の Transform
    Chaso::Scene *scene = nullptr;                      ///< 所属シーン
    const Chaso::TransformComponent *camTr = nullptr;   ///< 自機（カメラ）の Transform
    Chaso::Vector3 camRight = {0.0f, 0.0f, 0.0f};   ///< 自機の進行方向に対して右向き
    Chaso::Vector3 toCam = {0.0f, 0.0f, 0.0f};      ///< 自身から自機へのベクトル
    float dist = 0.0f;                           ///< 自機までの距離
    bool inFront = false;                        ///< 自機から見て前方にいるか
    Chaso::Vector3 home = {0.0f, 0.0f, 0.0f};       ///< 陣取る位置
  };

  /// @brief 生存中・撃破後に共通する毎フレームの前処理
  /// @details 時間を進め、水面の高さを一度だけ調べ、部位を（未作成なら）作り、被弾フラッシュを部位にも反映する。
  /// @param dt 前フレームからの経過秒数
  /// @return 自身の Transform。dt が 0 以下、または Transform / シーンが無ければ nullptr（このフレームは何もしない）
  Chaso::TransformComponent *BeginFrame(float dt) {
    if (dt <= 0.0f) return nullptr;
    auto *tr = GetComponent<Chaso::TransformComponent>();
    Chaso::Scene *scene = GetScene();
    if (!tr || !scene) return nullptr;
    time_ += dt;

    // 水面の高さは最初に一度だけ調べる（飛行高度と落下時の着水判定に使う）
    if (!waterChecked_) {
      hasWater_ = WaterCameraFx::TryFindWaterY(scene, waterY_);
      waterChecked_ = true;
    }
    // 部位は最初の Update で作る（OnCreate 時点ではまだスポナーの生成処理の途中のため）
    if (!partsBuilt_) BuildParts(scene);
    SyncPartsFlash();
    return tr;
  }

  /// @brief 被弾フラッシュ（赤）を部位にも反映する
  /// @details 胴の色は基底がフラッシュ時間の終わりに戻すので、ここでは部位だけ面倒を見る。
  void SyncPartsFlash() {
    if (GetFlashTimer() > 0.0f && !partsFlashing_) {
      partsFlashing_ = true;
      for (const auto &p : parts_) p->SetColor(kHitFlashColor);
    } else if (GetFlashTimer() <= 0.0f && partsFlashing_) {
      partsFlashing_ = false;
      for (const auto &p : parts_) p->RestoreColor();
    }
  }

  // ------------------------------------------------------------------
  // 部位
  // ------------------------------------------------------------------

  /// @brief 頭・くちばし・尾・翼を生成する
  /// @details 大きさは胴（スポナーが作る球）の z スケール u を基準にしているので、
  ///          スポナーの enemyScale を変えれば鳥全体の大きさが変わる。
  ///          当たり判定は胴の球だけ（翼には付けない：翼の端に当たるのは見た目より判定が大きく感じるため）。
  /// @param scene 部位を生成するシーン
  void BuildParts(Chaso::Scene *scene) {
    partsBuilt_ = true;
    Chaso::Entity *self = GetEntity();
    if (!scene || !self) return;
    // モデルで描くときは部位は要らない（翼はモデルの骨で動く）
    if (IsModelVisual()) return;

    /// @brief 部位クラスの生成関数の型（BirdDetail::MakeBirdPart<T> を入れる）
    using PartFactory = std::unique_ptr<BirdDetail::BirdPart> (*)(const BirdDetail::BirdPartInit &);
    /// @brief 部位 1 つぶんの生成仕様（生成関数・左右・形状・大きさ・位置・色）
    struct Spec { PartFactory make; float side; Chaso::PrimitiveType type; Chaso::Vector3 size; Chaso::Vector3 offset; Chaso::Vector4 color; };
    const std::array<Spec, 7> specs = {{
        // 大きさ・位置は BirdDetail の kHeadShape など（胴の半長 u を 1 とする）。左の内側の翼だけ位置の x を反転する
        {&BirdDetail::MakeBirdPart<BirdDetail::BirdHeadPart>, 0.0f, Chaso::PrimitiveType::Sphere, BirdDetail::kHeadShape.size, BirdDetail::kHeadShape.offset, headColor_},
        {&BirdDetail::MakeBirdPart<BirdDetail::BirdHeadPart>, 0.0f, Chaso::PrimitiveType::Sphere, BirdDetail::kBeakShape.size, BirdDetail::kBeakShape.offset, beakColor_},
        {&BirdDetail::MakeBirdPart<BirdDetail::BirdTailPart>, 0.0f, Chaso::PrimitiveType::Box, BirdDetail::kTailShape.size, BirdDetail::kTailShape.offset, wingColor_},
        {&BirdDetail::MakeBirdPart<BirdDetail::BirdInnerWingPart>, 1.0f, Chaso::PrimitiveType::Box, BirdDetail::kInnerWingShape.size, BirdDetail::kInnerWingShape.offset, wingColor_},
        {&BirdDetail::MakeBirdPart<BirdDetail::BirdInnerWingPart>, -1.0f, Chaso::PrimitiveType::Box, BirdDetail::kInnerWingShape.size,
         {-BirdDetail::kInnerWingShape.offset.x, BirdDetail::kInnerWingShape.offset.y, BirdDetail::kInnerWingShape.offset.z}, wingColor_},
        {&BirdDetail::MakeBirdPart<BirdDetail::BirdOuterWingPart>, 1.0f, Chaso::PrimitiveType::Box, BirdDetail::kOuterWingShape.size, BirdDetail::kOuterWingShape.offset, wingTipColor_},
        {&BirdDetail::MakeBirdPart<BirdDetail::BirdOuterWingPart>, -1.0f, Chaso::PrimitiveType::Box, BirdDetail::kOuterWingShape.size, BirdDetail::kOuterWingShape.offset, wingTipColor_},
    }};

    // 仕様どおりに部位を生成する。位置・大きさは UpdateParts で毎フレーム書き込むので仮の値でよい
    auto *selfTr = self->GetComponent<Chaso::TransformComponent>();
    for (const Spec &sp : specs) {
      auto e = scene->CreateEntity(self->GetName() + "_part");
      if (!e) continue;
      e->SetParentGuid(self->Guid()); // Hierarchy で鳥の下にまとまるように（描画上の親子ではない）
      auto &ptr = e->AddComponent<Chaso::TransformComponent>();
      if (selfTr) ptr.position = selfTr->position;
      ptr.scale = {kPartInitialScale, kPartInitialScale, kPartInitialScale};
      auto &pm = e->AddComponent<Chaso::PrimitiveMeshComponent>();
      pm.type = sp.type;
      pm.color = sp.color;
      scene->InitDynamicEntityRuntime(*e);
      BirdDetail::SyncPrimitive(*e);
      parts_.push_back(sp.make(BirdDetail::BirdPartInit{e, sp.side, sp.size, sp.offset, sp.color}));
    }
  }

  /// @brief 部位の姿勢を胴に合わせて書き込む
  /// @param bodyPos 胴（自身）のワールド位置
  /// @note 外側の翼は内側の翼の外端を基準にするため、1 パス目（PoseJoint）で内側の翼を先に処理し、
  ///       2 パス目（Pose）で残りの部位を処理する。部位ごとの置き方は各部位クラスが決める。
  void UpdateParts(const Chaso::Vector3 &bodyPos) {
    BirdDetail::PartPoseContext ctx{};
    ctx.bodyPos = bodyPos;
    ctx.body = BirdDetail::BodyMatrix(yaw_, pitchUp_, roll_);
    ctx.u = (std::max)(std::fabs(baseScale_.z), BirdDetail::kMinScale);
    ctx.innerAngle = innerAngle_;
    ctx.outerAngle = outerAngle_;
    ctx.windupAmount = windupAmount_;
    ctx.elbow[0] = {0.0f, 0.0f, 0.0f};
    ctx.elbow[1] = {0.0f, 0.0f, 0.0f};

    for (const auto &p : parts_) p->PoseJoint(ctx);
    for (const auto &p : parts_) p->Pose(ctx);

    // 胴
    if (auto *tr = GetComponent<Chaso::TransformComponent>()) tr->rotation = BirdDetail::ToEngineEuler(ctx.body);
  }

  /// @brief 胴と全部位の色を元の色から tint へ amount だけ寄せる（0 で元どおり）
  /// @param tint 寄せる先の色
  /// @param amount 寄せる度合い（0..1）
  void TintAll(const Chaso::Vector4 &tint, float amount) {
    if (amount <= 0.0f) RestoreColor();
    else ApplyColor(BirdDetail::Lerp4(GetOriginalColor(), tint, amount));
    for (const auto &p : parts_) p->Tint(tint, amount);
  }

  // ------------------------------------------------------------------
  // 動き
  // ------------------------------------------------------------------

  /// @brief 目標へ向かう（arrive 操舵）。目標が baseVel で動いているならそれも足す
  /// @param tr 移動させる自身の Transform
  /// @param target 目標位置
  /// @param baseVel 目標自体の移動速度
  /// @param topSpeed 目標へ向かう成分の最高速
  /// @param dt 前フレームからの経過秒数
  void Steer(Chaso::TransformComponent *tr, const Chaso::Vector3 &target, const Chaso::Vector3 &baseVel, float topSpeed, float dt) {
    const Chaso::Vector3 to = BirdDetail::Sub(target, tr->position);
    const float d = BirdDetail::Len(to);
    Chaso::Vector3 desired = baseVel;
    if (d > kMinDistance) {
      const float sp = topSpeed * (std::min)(1.0f, d / (std::max)(arriveRadius_, kMinArriveRadius));
      desired = BirdDetail::Add(desired, BirdDetail::Scale(to, sp / d));
    }
    // 速度差を 1/steerGain 秒（既定 0.5 秒）で詰めるくらいの加速度を出し、maxAccel で頭打ちにする
    Chaso::Vector3 acc = BirdDetail::Scale(BirdDetail::Sub(desired, velocity_), p_.steerGain);
    const float al = BirdDetail::Len(acc);
    if (al > maxAccel_) acc = BirdDetail::Scale(acc, maxAccel_ / al);
    lastAccel_ = acc;
    velocity_ = BirdDetail::Add(velocity_, BirdDetail::Scale(acc, dt));
    Integrate(tr, dt);
  }

  /// @brief 速度を上限で抑えて位置を進め、天井と水面の間に収める
  /// @param tr 移動させる自身の Transform
  /// @param dt 前フレームからの経過秒数
  void Integrate(Chaso::TransformComponent *tr, float dt) {
    const float sp = BirdDetail::Len(velocity_);
    const float cap = maxSpeed_ * p_.speedCapRatio; // 自機の速度を足すぶん少し余裕を持たせる
    if (sp > cap) velocity_ = BirdDetail::Scale(velocity_, cap / sp);
    tr->position = BirdDetail::Add(tr->position, BirdDetail::Scale(velocity_, dt));
    // 天井と水面の間に収める
    const float floorY = (hasWater_ ? waterY_ : kNoWaterY) + p_.floorMargin;
    if (tr->position.y > ceilingY_ - p_.ceilingMargin) { tr->position.y = ceilingY_ - p_.ceilingMargin; velocity_.y = (std::min)(velocity_.y, 0.0f); }
    if (tr->position.y < floorY) { tr->position.y = floorY; velocity_.y = (std::max)(velocity_.y, 0.0f); }
  }

  /// @brief 機首方位・ピッチ・バンクを速度と状態から決める
  /// @param toCam 自身から自機（カメラ）へのベクトル
  /// @param dt 前フレームからの経過秒数
  /// @note 状態クラスの関数（FacesPlayer）を呼ぶため、状態クラスの定義より後（クラス定義の外）で定義する。
  void UpdateAttitude(const Chaso::Vector3 &toCam, float dt);

  /// @brief 羽ばたきの角度（内側・外側の翼）を決める
  /// @param dt 前フレームからの経過秒数
  void UpdateFlap(float dt) {
    const float amp = flapAmplitudeDeg_ * BirdDetail::kDeg;
    const float dihedral = dihedralDeg_ * BirdDetail::kDeg;

    // 加速・上昇しているほど強く羽ばたく。巡航中は弱めに（滑空っぽく）
    const float effort = std::clamp(BirdDetail::Len(lastAccel_) / (std::max)(maxAccel_, kMinAccel) + velocity_.y * p_.flapClimbEffort,
                                    p_.flapEffortMin, 1.0f);
    const float freq = flapFrequency_ * (p_.flapFreqBase + p_.flapFreqEffort * effort) * (1.0f + windupAmount_ * p_.windupFlapBoost);
    flapPhase_ += 2.0f * BirdDetail::kPi * freq * dt;
    if (flapPhase_ > 2.0f * BirdDetail::kPi) flapPhase_ -= 2.0f * BirdDetail::kPi;

    flapEffort_ = effort;
    flapFreq_ = freq;

    float inner = dihedral + amp * effort * std::sin(flapPhase_);
    float outer = amp * p_.outerFlapRatio * effort * std::sin(flapPhase_ - p_.outerFlapLag);

    if (windupAmount_ > 0.0f) {
      // ため：翼を高く掲げて小刻みに震わせる → 振り下ろし
      const float tremble = std::sin(time_ * p_.windupTrembleFreq) * p_.windupTrembleDeg * BirdDetail::kDeg;
      const float raisedInner = p_.raisedInnerDeg * BirdDetail::kDeg + tremble;
      const float raisedOuter = p_.raisedOuterDeg * BirdDetail::kDeg;
      const float downInner = p_.throwInnerDeg * BirdDetail::kDeg;
      const float downOuter = p_.throwOuterDeg * BirdDetail::kDeg;
      const float ti = throwAmount_ * throwAmount_;
      const float wInner = raisedInner + (downInner - raisedInner) * ti;
      const float wOuter = raisedOuter + (downOuter - raisedOuter) * ti;
      inner += (wInner - inner) * windupAmount_;
      outer += (wOuter - outer) * windupAmount_;
    }
    innerAngle_ = inner;
    outerAngle_ = outer;
  }

  /// @brief モデルで描くとき、状態に合ったクリップを再生する（プリミティブのときは何もしない）
  /// @details どのクリップを再生するかは現在の状態クラス（PlayModelClip）が決める。
  /// @note 状態クラスの関数を呼ぶため、状態クラスの定義より後（クラス定義の外）で定義する。
  void UpdateModelClip();

  /// @brief 飛行中のクリップを再生する（ため・投擲以外の状態の既定）
  /// @details 羽ばたきの強さ（UpdateFlap の effort）で Flap / Cruise を選び、
  ///          羽ばたきの速さ（freq）は再生速度で合わせる。クリップは kModelFlapHz で作ってある。
  /// @param anim 自身の AnimationComponent
  void PlayFlightClip(Chaso::AnimationComponent &anim) {
    // 強く羽ばたくか（ばたつかないよう少し幅を持たせて切り替える）
    strongFlap_ = strongFlap_ ? (flapEffort_ > kStrongFlapOff) : (flapEffort_ > kStrongFlapOn);
    anim.speed = flapFreq_ / kModelFlapHz;
    anim.PlayClip(strongFlap_ ? "Flap" : "Cruise", kFlightClipBlend);
  }

  /// @brief 撃破後のクリップを再生する（空中は Fall、着水後は Float。プリミティブのときは何もしない）
  /// @param tr 自身の Transform（着水の判定に使う）
  void PlayDefeatedClip(const Chaso::TransformComponent *tr) {
    Chaso::AnimationComponent *anim = ModelAnimation();
    if (!anim) return;
    const bool inWater = hasWater_ && tr && tr->position.y <= waterY_;
    anim->speed = 1.0f;
    anim->PlayClip(inWater ? "Float" : "Fall", kDefeatedClipBlend);
  }

  /// @brief 撃破後：翼が止まって錐もみしながら落ち、水面に落ちたらゆっくり沈む
  /// @param tr 自身の Transform
  /// @param dt 前フレームからの経過秒数
  void UpdateDeath(Chaso::TransformComponent *tr, float dt) {
    const bool inWater = hasWater_ && tr->position.y <= waterY_;
    // 空中：重力で落としつつ水平速度を減衰させ、ロールで錐もみ・機首を下げる
    if (!inWater) {
      velocity_.y -= p_.deathGravity * dt;
      velocity_.x *= std::exp(-p_.deathAirDrag * dt);
      velocity_.z *= std::exp(-p_.deathAirDrag * dt);
      roll_ += deathSpin_ * dt;
      pitchUp_ += (p_.deathPitchDeg * BirdDetail::kDeg - pitchUp_) * (std::min)(1.0f, dt * p_.deathPoseRate);
      innerAngle_ = p_.deathWingDeg * BirdDetail::kDeg + std::sin(time_ * p_.deathFlutterFreq) * p_.deathFlutterDeg * BirdDetail::kDeg;
      outerAngle_ = p_.deathOuterWingDeg * BirdDetail::kDeg;
    } else {
      // 着水：初回だけしぶきを出し、一定速度で沈めながら翼を畳む
      if (!splashed_) {
        splashed_ = true;
        BirdDetail::SpawnFeatherPuff(GetScene(), GetSceneContext(), tr->position, kSplashPuffCount,
                                     (std::max)(baseScale_.z, kPuffMinBodyScale) * kPuffBodyRatio, kSplashPuffColor);
      }
      velocity_ = {velocity_.x * std::exp(-p_.sinkDrag * dt), -p_.sinkSpeed, velocity_.z * std::exp(-p_.sinkDrag * dt)};
      innerAngle_ += (p_.sinkWingDeg * BirdDetail::kDeg - innerAngle_) * (std::min)(1.0f, dt * p_.deathPoseRate);
      outerAngle_ += (0.0f - outerAngle_) * (std::min)(1.0f, dt * p_.deathPoseRate);
      roll_ *= std::exp(-p_.sinkRollDamp * dt);
    }
    tr->position = BirdDetail::Add(tr->position, BirdDetail::Scale(velocity_, dt));
  }

  /// @brief 羽根を扇状に放つ
  /// @details 真ん中の 1 枚だけが自機（の少し先）を正確に狙い、両脇は「狙い点から左右へ
  ///          tan(角度差) × 距離 だけずれた点」を狙う。放つ位置は翼の端から端へ並べるが、
  ///          狙い点は羽根ごとに計算するので、翼の幅ぶん外れることはない。
  ///          止まっていれば真ん中の 1 枚だけが当たり、左右へ逃げると脇の羽根に当たる。
  /// @param scene 羽根を生成するシーン
  /// @param tr 自身の Transform（放つ位置の基準）
  /// @param targetPos 狙う自機（カメラ）の位置
  void ThrowFeathers(Chaso::Scene *scene, const Chaso::TransformComponent &tr, const Chaso::Vector3 &targetPos) {
    if (!scene) return;
    // 着弾までの時間 × 自機の速度 × featherLead だけ先を狙う（偏差撃ち）
    const Chaso::Vector3 &camVel = player_.Velocity();
    const float flight = BirdDetail::Len(BirdDetail::Sub(targetPos, tr.position)) / (std::max)(featherSpeed_, kMinFeatherSpeed);
    const float lead = std::clamp(featherLead_, 0.0f, 1.0f);
    const Chaso::Vector3 aim = {targetPos.x + camVel.x * flight * lead, targetPos.y, targetPos.z + camVel.z * flight * lead};

    const Chaso::Vector3 toAim = BirdDetail::Sub(aim, tr.position);
    const float aimDist = BirdDetail::Len(toAim);
    if (aimDist < kMinDistance) return;
    // 狙いの横方向（水平面内で、狙い方向に直交）
    const Chaso::Vector3 side = BirdDetail::Normalize({toAim.z, 0.0f, -toAim.x}, {1.0f, 0.0f, 0.0f});

    const float u = (std::max)(std::fabs(baseScale_.z), BirdDetail::kMinScale);
    const float halfSpan = u * p_.featherSpawnHalfSpan; // 翼の端から端まで並べる
    const int n = (std::max)(featherCount_, 1);
    const float fs = (std::max)(featherScale_, BirdDetail::kMinScale) * u;

    for (int k = 0; k < n; ++k) {
      const float c = (n == 1) ? 0.0f : (static_cast<float>(k) / static_cast<float>(n - 1)) * 2.0f - 1.0f; // -1..1
      const float offsetDeg = (static_cast<float>(k) - static_cast<float>(n - 1) * 0.5f) * featherSpreadDeg_;
      const Chaso::Vector3 spawn = BirdDetail::Add(tr.position, BirdDetail::Scale(side, c * halfSpan));
      const Chaso::Vector3 goal = BirdDetail::Add(aim, BirdDetail::Scale(side, std::tan(offsetDeg * BirdDetail::kDeg) * aimDist));
      const Chaso::Vector3 dir = BirdDetail::Normalize(BirdDetail::Sub(goal, spawn));

      // 羽根エンティティを生成し、FeatherScript へ速度・ダメージ・水面高さ・向きを pendingData で渡す
      auto f = scene->CreateEntity("Feather");
      if (!f) continue;
      if (Chaso::Entity *me = GetEntity()) PlayerActions::SetOwner(*f, me->Guid()); // 弾き返しの返し先
      auto &ftr = f->AddComponent<Chaso::TransformComponent>();
      ftr.position = spawn;
      ftr.scale = {kFeatherShape.x * fs, kFeatherShape.y * fs, kFeatherShape.z * fs};

      auto &pm = f->AddComponent<Chaso::PrimitiveMeshComponent>();
      pm.type = Chaso::PrimitiveType::Sphere;
      pm.color = featherColor_;

      auto &nsc = f->AddComponent<Chaso::NativeScriptComponent>();
      nsc.AddScript("FeatherScript");
      if (!nsc.scripts.empty()) {
        nsc.scripts.back().pendingData = {
            {"speed", featherSpeed_},
            {"damage", featherDamage_},
            {"waterY", hasWater_ ? waterY_ : kNoWaterY},
            {"dir", {dir.x, dir.y, dir.z}},
        };
      }
      nsc.SetScene(scene);
      if (GetSceneContext()) nsc.SetSceneContext(GetSceneContext());
      f->SetTag("no_shadow", 1);
      scene->InitDynamicEntityRuntime(*f);
      BirdDetail::SyncPrimitive(*f);
    }
    Chaso::Log::Print("[BirdEnemyScript] Threw feathers!");
  }

  // ------------------------------------------------------------------
  // 定数（調整対象ではない技術的な値・見た目の固定値）
  // ------------------------------------------------------------------
  static constexpr int kDefaultHp = 2;                  ///< 鳥の既定 HP（データ側で指定が無いとき）
  static constexpr float kDefaultDeathDuration = 2.4f;  ///< 鳥の既定の撃破演出時間（秒）
  static constexpr float kMinDistance = 1e-3f;          ///< これより近いと向き・内積を計算しない（割り算・正規化が不安定）
  static constexpr float kMinArriveRadius = 0.1f;       ///< arriveRadius の下限（0 割りを防ぐ）
  static constexpr float kMinAccel = 0.1f;              ///< 羽ばたきの強さを求めるときの maxAccel の下限（0 割りを防ぐ）
  static constexpr float kMinDuration = 0.01f;          ///< ため・振り下ろし時間の下限（0 割りを防ぐ）
  static constexpr float kMinFeatherSpeed = 1.0f;       ///< 着弾時間を求めるときの羽根の速さの下限（0 割りを防ぐ）
  static constexpr float kPitchMinHorizSpeed = 1.0f;    ///< ピッチを求めるときの水平速度の下限（低速で機首が立ちすぎないように）
  static constexpr float kGravity = 9.8f;               ///< バンク角を横加速度から求めるときの重力加速度
  static constexpr float kNoWaterY = -1000.0f;          ///< 水面が無いシーンで水面の代わりに使う高さ
  static constexpr float kPartInitialScale = 0.01f;     ///< 部位を生成した直後の仮の大きさ（UpdateParts で上書きする）
  static constexpr float kStrongFlapOn = 0.62f;         ///< モデル：羽ばたきの強さがこれを超えたら Flap（強）へ切り替える
  static constexpr float kStrongFlapOff = 0.5f;         ///< モデル：Flap（強）中にこれ以下へ落ちたら Cruise（弱）へ戻す
  static constexpr float kFlightClipBlend = 0.3f;       ///< 飛行クリップ（Flap / Cruise）のクロスフェード秒数
  static constexpr float kDefeatedClipBlend = 0.25f;    ///< 撃破後クリップ（Fall / Float）のクロスフェード秒数
  static constexpr float kWindupClipBlend = 0.12f;      ///< ためクリップのクロスフェード秒数
  static constexpr float kThrowClipBlend = 0.03f;       ///< 振り下ろしクリップのクロスフェード秒数（ためから間を空けない）
  static constexpr float kModelThrowSec = 0.18f;        ///< bird.glb の Throw クリップの長さ（秒）
  static constexpr int kMaxFeatherCount = 15;           ///< インスペクタで設定できる羽根の枚数の上限
  static constexpr int kMaxFeatherDamage = 10;          ///< インスペクタで設定できる羽根のダメージの上限
  static constexpr Chaso::Vector3 kFeatherShape = {0.11f, 0.03f, 0.5f};    ///< 羽根の形（幅・厚み・長さ。featherScale × u に掛ける）
  static constexpr Chaso::Vector4 kHitFlashColor = {1.0f, 0.2f, 0.2f, 1.0f}; ///< 被弾フラッシュで部位に付ける色（赤）
  static constexpr float kPuffMinBodyScale = 0.3f;      ///< 羽毛の粒の大きさを決めるときの胴のスケールの下限
  static constexpr float kPuffBodyRatio = 0.12f;        ///< 羽毛の粒の大きさ（胴のスケールに対する倍率）
  static constexpr int kSplashPuffCount = 8;            ///< 着水したときに散らす粒の数
  static constexpr int kHitPuffCount = 5;               ///< 被弾したときに散らす粒の数
  static constexpr int kDefeatPuffCount = 16;           ///< 撃ち落とされたときに散らす粒の数
  static constexpr Chaso::Vector4 kSplashPuffColor = {0.85f, 0.93f, 1.0f, 0.8f}; ///< 着水しぶきの粒の色
  static constexpr Chaso::Vector4 kHitPuffColor = {0.97f, 0.97f, 0.95f, 0.95f};  ///< 被弾時の羽毛の粒の色
  static constexpr float kSideHashX = 0.37f;            ///< 陣取る側を生成位置から決めるハッシュの x 係数
  static constexpr float kSideHashZ = 0.71f;            ///< 陣取る側を生成位置から決めるハッシュの z 係数
  static constexpr float kPhaseHashX = 1.3f;            ///< 羽ばたきの位相を生成位置から決めるハッシュの x 係数
  static constexpr float kPhaseHashZ = 0.7f;            ///< 羽ばたきの位相を生成位置から決めるハッシュの z 係数

  /// @struct Params
  /// @brief 動きの調整値（シーン JSON に保存し、Inspector で調整する）
  struct Params {
    // --- 位置取り ---
    float frontDotThreshold = 0.35f;   ///< 自機から見て「前方」とみなす内積の下限
    float homeSwayFreq = 0.45f;        ///< 陣取る位置が左右に流れる速さ (rad/s)
    float homeSwayAmp = 3.0f;          ///< 陣取る位置が左右に流れる幅 (m)
    float homeBobFreq = 0.9f;          ///< 陣取る位置が上下にうねる速さ (rad/s)
    float homeBobAmp = 1.0f;           ///< 陣取る位置が上下にうねる幅 (m)
    float homeCeilingMargin = 1.0f;    ///< 陣取る位置を天井からこれだけ下げる (m)
    float sideDecideMin = 0.5f;        ///< 自機からの横ずれがこれ (m) を超えるときだけ陣取る側を決め直す
    float waitCircleRadius = 6.0f;     ///< 待機中に旋回する円の半径 (m)
    float waitCircleFreq = 0.5f;       ///< 待機中に旋回する速さ (rad/s)
    float waitSpeedRatio = 0.5f;       ///< 待機中の速さ（maxSpeed に対する割合）
    float fireArriveRatio = 1.5f;      ///< 陣取る位置まで arriveRadius のこの倍以内に来ていれば撃てる
    // --- 飛行 ---
    float steerGain = 2.0f;            ///< 目標速度との差を詰める強さ (1/s)。2 で約 0.5 秒
    float speedCapRatio = 1.5f;        ///< 速度の上限（maxSpeed に対する倍率。自機の速度を足すぶんの余裕）
    float floorMargin = 1.5f;          ///< 水面からこれより下へは行かない (m)
    float ceilingMargin = 0.5f;        ///< 天井からこれより上へは行かない (m)
    float hoverSpeed = 2.0f;           ///< 水平の速さがこれ未満なら自機の方を向く (m/s)
    float maxPitchDeg = 30.0f;         ///< 飛行中の機首上げ・下げの上限（度）
    float windupPitchDeg = 28.0f;      ///< ためで胸を張って機首を上げる角（度）
    float pitchRate = 6.0f;            ///< ピッチを目標へ寄せる速さ (1/s)
    float rollRate = 4.0f;             ///< バンクを目標へ寄せる速さ (1/s)
    // --- 羽ばたき ---
    float flapClimbEffort = 0.08f;     ///< 上昇速度 1 m/s あたりに羽ばたきを強める量
    float flapEffortMin = 0.35f;       ///< 羽ばたきの強さの下限（巡航時の滑空ぎみの強さ）
    float flapFreqBase = 0.8f;         ///< 羽ばたきの速さの基準倍率（強さ 0 のとき）
    float flapFreqEffort = 0.4f;       ///< 強さ 1 で羽ばたきの速さに足す倍率
    float windupFlapBoost = 1.5f;      ///< ためきったときに羽ばたきの速さに足す倍率
    float outerFlapRatio = 0.6f;       ///< 外側の翼の振れ幅（内側に対する割合）
    float outerFlapLag = 0.7f;         ///< 外側の翼の羽ばたきの位相の遅れ (rad)
    // --- ため・投擲 ---
    float windupTrembleFreq = 40.0f;   ///< ため中に翼を震わせる速さ (rad/s)
    float windupTrembleDeg = 4.0f;     ///< ため中に翼を震わせる幅（度）
    float raisedInnerDeg = 70.0f;      ///< ためで振り上げた内側の翼の角度（度）
    float raisedOuterDeg = 25.0f;      ///< ためで振り上げた外側の翼の角度（度）
    float throwInnerDeg = -40.0f;      ///< 振り下ろしきった内側の翼の角度（度）
    float throwOuterDeg = -20.0f;      ///< 振り下ろしきった外側の翼の角度（度）
    float windupBrake = 5.0f;          ///< ため中に減速する強さ (1/s)
    float blinkFreqStart = 10.0f;      ///< ため始めの明滅の速さ (rad/s)
    float blinkFreqGain = 30.0f;       ///< ためきるまでに明滅の速さへ足す量 (rad/s)
    float blinkTintMin = 0.35f;        ///< ため始めの明滅の濃さ
    float blinkTintGain = 0.65f;       ///< ためきるまでに明滅の濃さへ足す量
    float recoilBack = 4.0f;           ///< 投擲の反動で後ろへ下がる速さ (m/s)
    float recoilUp = 3.0f;             ///< 投擲の反動で浮き上がる速さ (m/s)
    float flinchCooldownRatio = 0.5f;  ///< ため中にひるんだときの次に撃てるまでの待ち（fireInterval に対する割合）
    float flinchHop = 2.0f;            ///< ひるんだときに跳ね上がる速さ (m/s)
    float featherSpawnHalfSpan = 2.2f; ///< 羽根を並べる幅の半分（胴の半長 u 単位。翼の端から端まで）
    // --- 撃破後 ---
    float deathSpinSpeed = 6.0f;       ///< 撃ち落とされたときの錐もみの速さ (rad/s)
    float deathGravity = 9.8f;         ///< 落下中の重力加速度
    float deathAirDrag = 0.8f;         ///< 落下中の水平速度の減衰 (1/s)
    float deathPitchDeg = -50.0f;      ///< 落下中に向ける機首の角度（度。負で下向き）
    float deathPoseRate = 3.0f;        ///< 撃破後に機首・翼を目標の角度へ寄せる速さ (1/s)
    float deathWingDeg = 15.0f;        ///< 落下中の内側の翼の角度（度）
    float deathFlutterFreq = 25.0f;    ///< 落下中に翼がばたつく速さ (rad/s)
    float deathFlutterDeg = 10.0f;     ///< 落下中に翼がばたつく幅（度）
    float deathOuterWingDeg = 35.0f;   ///< 落下中の外側の翼の角度（度）
    float sinkDrag = 4.0f;             ///< 着水後の水平速度の減衰 (1/s)
    float sinkSpeed = 0.8f;            ///< 着水後に沈む速さ (m/s)
    float sinkWingDeg = -5.0f;         ///< 着水後に畳む内側の翼の角度（度）
    float sinkRollDamp = 2.0f;         ///< 着水後にロールが戻る速さ (1/s)
  };
  Params p_; ///< 動きの調整値

  /// @brief 既存の float の調整値の表（キー名は以前の Serialize と同じ。保存・読み込み・Inspector で共通に使う）
  /// @return 表
  std::array<TuningTable::Field, 25> TuningFields_() {
    return {{
        {"detectDistance", &detectDistance_, 0.5f, 5.0f, 200.0f, "この距離に自機が来たら動き出す"},
        {"preferredDistance", &preferredDistance_, 0.5f, 3.0f, 80.0f, "自機の前方このくらいの距離に陣取る"},
        {"sideOffset", &sideOffset_, 0.1f, 0.0f, 30.0f, "自機の正面から左右へずれる量"},
        {"flyHeight", &flyHeight_, 0.1f, 1.0f, 40.0f, "水面からの飛行高度 (m)"},
        {"ceilingY", &ceilingY_, 0.5f, -100.0f, 1000.0f, "これより上へは行かない（ワールド y）"},
        {"maxSpeed", &maxSpeed_, 0.1f, 1.0f, 60.0f, "最高速 (m/s)"},
        {"maxAccel", &maxAccel_, 0.1f, 1.0f, 100.0f, "最大加速度。小さいほど大回りになる"},
        {"arriveRadius", &arriveRadius_, 0.1f, 0.5f, 50.0f, "目標までこの距離を切ると減速を始める"},
        {"turnRate", &turnRate_, 0.05f, 0.1f, 20.0f, "機首の向きを変える速さ (rad/s)"},
        {"bankFactor", &bankFactor_, 0.05f, 0.0f, 3.0f, "旋回時の傾きの強さ"},
        {"maxBankDeg", &maxBankDeg_, 0.5f, 0.0f, 90.0f, "旋回時の傾きの上限（度）"},
        {"flapFrequency", &flapFrequency_, 0.05f, 0.1f, 10.0f, "巡航時の羽ばたき (Hz)"},
        {"flapAmplitudeDeg", &flapAmplitudeDeg_, 0.5f, 0.0f, 80.0f, "羽ばたきの振れ幅（度）"},
        {"dihedralDeg", &dihedralDeg_, 0.5f, -30.0f, 30.0f, "翼の上反角（羽ばたきの中心）"},
        {"fireMinDistance", &fireMinDistance_, 0.5f, 0.0f, 100.0f, "羽根を放つ最小距離"},
        {"fireMaxDistance", &fireMaxDistance_, 0.5f, 1.0f, 150.0f, "羽根を放つ最大距離"},
        {"fireInterval", &fireInterval_, 0.1f, 0.3f, 20.0f, "撃ってから次に撃てるまで（秒）"},
        {"firstFireDelay", &firstFireDelay_, 0.1f, 0.0f, 20.0f, "動き出してから最初に撃てるまで（秒）"},
        {"windupDuration", &windupDuration_, 0.05f, 0.0f, 5.0f, "ため時間（秒）"},
        {"throwDuration", &throwDuration_, 0.01f, 0.0f, 2.0f, "翼を振り下ろす時間（秒）"},
        {"recoverDuration", &recoverDuration_, 0.05f, 0.0f, 5.0f, "撃ったあと陣取りに戻るまで（秒）"},
        {"featherSpreadDeg", &featherSpreadDeg_, 0.1f, 0.0f, 45.0f, "隣り合う羽根の角度差（度）"},
        {"featherSpeed", &featherSpeed_, 0.1f, 1.0f, 80.0f, "羽根の速さ (m/s)"},
        {"featherLead", &featherLead_, 0.01f, 0.0f, 1.0f, "自機の移動をどれだけ読むか（0..1）"},
        {"featherScale", &featherScale_, 0.01f, 0.05f, 5.0f, "羽根の大きさの倍率"},
    }};
  }

  /// @brief 動きの調整値（p_）の表（保存・読み込み・Inspector で共通に使う）
  /// @return 表
  std::array<TuningTable::Field, 56> ParamFields_() {
    return {{
        {"frontDotThreshold", &p_.frontDotThreshold, 0.01f, -1.0f, 1.0f, "自機から見て前方とみなす内積の下限"},
        {"homeSwayFreq", &p_.homeSwayFreq, 0.01f, 0.0f, 5.0f, nullptr},
        {"homeSwayAmp", &p_.homeSwayAmp, 0.05f, 0.0f, 20.0f, "陣取る位置が左右に流れる幅 (m)"},
        {"homeBobFreq", &p_.homeBobFreq, 0.01f, 0.0f, 5.0f, nullptr},
        {"homeBobAmp", &p_.homeBobAmp, 0.05f, 0.0f, 10.0f, "陣取る位置が上下にうねる幅 (m)"},
        {"homeCeilingMargin", &p_.homeCeilingMargin, 0.05f, 0.0f, 10.0f, nullptr},
        {"sideDecideMin", &p_.sideDecideMin, 0.05f, 0.0f, 10.0f, nullptr},
        {"waitCircleRadius", &p_.waitCircleRadius, 0.1f, 0.0f, 50.0f, "待機中に旋回する円の半径 (m)"},
        {"waitCircleFreq", &p_.waitCircleFreq, 0.01f, 0.0f, 5.0f, nullptr},
        {"waitSpeedRatio", &p_.waitSpeedRatio, 0.01f, 0.0f, 2.0f, nullptr},
        {"fireArriveRatio", &p_.fireArriveRatio, 0.05f, 0.0f, 10.0f, nullptr},
        {"steerGain", &p_.steerGain, 0.05f, 0.0f, 20.0f, "目標速度との差を詰める強さ (1/s)"},
        {"speedCapRatio", &p_.speedCapRatio, 0.05f, 1.0f, 5.0f, nullptr},
        {"floorMargin", &p_.floorMargin, 0.05f, 0.0f, 20.0f, "水面からこれより下へは行かない (m)"},
        {"ceilingMargin", &p_.ceilingMargin, 0.05f, 0.0f, 20.0f, "天井からこれより上へは行かない (m)"},
        {"hoverSpeed", &p_.hoverSpeed, 0.05f, 0.0f, 20.0f, "これより遅いと自機の方を向く (m/s)"},
        {"maxPitchDeg", &p_.maxPitchDeg, 0.5f, 0.0f, 90.0f, nullptr},
        {"windupPitchDeg", &p_.windupPitchDeg, 0.5f, -90.0f, 90.0f, nullptr},
        {"pitchRate", &p_.pitchRate, 0.05f, 0.0f, 30.0f, nullptr},
        {"rollRate", &p_.rollRate, 0.05f, 0.0f, 30.0f, nullptr},
        {"flapClimbEffort", &p_.flapClimbEffort, 0.005f, 0.0f, 1.0f, nullptr},
        {"flapEffortMin", &p_.flapEffortMin, 0.01f, 0.0f, 1.0f, nullptr},
        {"flapFreqBase", &p_.flapFreqBase, 0.01f, 0.0f, 3.0f, nullptr},
        {"flapFreqEffort", &p_.flapFreqEffort, 0.01f, 0.0f, 3.0f, nullptr},
        {"windupFlapBoost", &p_.windupFlapBoost, 0.05f, 0.0f, 5.0f, nullptr},
        {"outerFlapRatio", &p_.outerFlapRatio, 0.01f, 0.0f, 2.0f, nullptr},
        {"outerFlapLag", &p_.outerFlapLag, 0.01f, -3.2f, 3.2f, nullptr},
        {"windupTrembleFreq", &p_.windupTrembleFreq, 0.5f, 0.0f, 100.0f, nullptr},
        {"windupTrembleDeg", &p_.windupTrembleDeg, 0.1f, 0.0f, 30.0f, nullptr},
        {"raisedInnerDeg", &p_.raisedInnerDeg, 0.5f, -90.0f, 90.0f, nullptr},
        {"raisedOuterDeg", &p_.raisedOuterDeg, 0.5f, -90.0f, 90.0f, nullptr},
        {"throwInnerDeg", &p_.throwInnerDeg, 0.5f, -90.0f, 90.0f, nullptr},
        {"throwOuterDeg", &p_.throwOuterDeg, 0.5f, -90.0f, 90.0f, nullptr},
        {"windupBrake", &p_.windupBrake, 0.05f, 0.0f, 30.0f, "ため中に減速する強さ (1/s)"},
        {"blinkFreqStart", &p_.blinkFreqStart, 0.5f, 0.0f, 100.0f, nullptr},
        {"blinkFreqGain", &p_.blinkFreqGain, 0.5f, 0.0f, 100.0f, nullptr},
        {"blinkTintMin", &p_.blinkTintMin, 0.01f, 0.0f, 1.0f, nullptr},
        {"blinkTintGain", &p_.blinkTintGain, 0.01f, 0.0f, 1.0f, nullptr},
        {"recoilBack", &p_.recoilBack, 0.05f, 0.0f, 20.0f, "投擲の反動で後ろへ下がる速さ (m/s)"},
        {"recoilUp", &p_.recoilUp, 0.05f, 0.0f, 20.0f, "投擲の反動で浮き上がる速さ (m/s)"},
        {"flinchCooldownRatio", &p_.flinchCooldownRatio, 0.01f, 0.0f, 2.0f, "ひるんだときの次弾までの待ち（間隔に対する割合）"},
        {"flinchHop", &p_.flinchHop, 0.05f, 0.0f, 20.0f, nullptr},
        {"featherSpawnHalfSpan", &p_.featherSpawnHalfSpan, 0.05f, 0.0f, 10.0f, nullptr},
        {"deathSpinSpeed", &p_.deathSpinSpeed, 0.1f, 0.0f, 30.0f, "撃ち落とされたときの錐もみの速さ (rad/s)"},
        {"deathGravity", &p_.deathGravity, 0.1f, 0.0f, 50.0f, nullptr},
        {"deathAirDrag", &p_.deathAirDrag, 0.01f, 0.0f, 10.0f, nullptr},
        {"deathPitchDeg", &p_.deathPitchDeg, 0.5f, -90.0f, 90.0f, nullptr},
        {"deathPoseRate", &p_.deathPoseRate, 0.05f, 0.0f, 30.0f, nullptr},
        {"deathWingDeg", &p_.deathWingDeg, 0.5f, -90.0f, 90.0f, nullptr},
        {"deathFlutterFreq", &p_.deathFlutterFreq, 0.5f, 0.0f, 100.0f, nullptr},
        {"deathFlutterDeg", &p_.deathFlutterDeg, 0.1f, 0.0f, 45.0f, nullptr},
        {"deathOuterWingDeg", &p_.deathOuterWingDeg, 0.5f, -90.0f, 90.0f, nullptr},
        {"sinkDrag", &p_.sinkDrag, 0.05f, 0.0f, 20.0f, nullptr},
        {"sinkSpeed", &p_.sinkSpeed, 0.01f, 0.0f, 10.0f, "着水後に沈む速さ (m/s)"},
        {"sinkWingDeg", &p_.sinkWingDeg, 0.5f, -90.0f, 90.0f, nullptr},
        {"sinkRollDamp", &p_.sinkRollDamp, 0.05f, 0.0f, 20.0f, nullptr},
    }};
  }

  // --- 索敵・位置取り ---
  float detectDistance_ = 70.0f;     ///< この距離に自機が来たら動き出す
  float preferredDistance_ = 22.0f;  ///< 自機の前方このくらいの距離に陣取る
  float sideOffset_ = 7.0f;          ///< 自機の正面から左右へずれる量（撃つたびに左右が入れ替わる）
  float flyHeight_ = 7.0f;           ///< 水面からの飛行高度 (m)
  float ceilingY_ = 1000.0f;         ///< これより上へは行かない（洞窟の天井など。ワールド y）
  bool swapSideAfterFire_ = true;    ///< 撃ったあと自機の正面を横切って反対側へ移る

  // --- 飛行 ---
  float maxSpeed_ = 15.0f;       ///< 最高速 (m/s)
  float maxAccel_ = 16.0f;       ///< 最大加速度 (m/s²)。小さいほど大回りになる
  float arriveRadius_ = 10.0f;   ///< 目標までこの距離を切ると減速を始める
  float turnRate_ = 3.5f;        ///< 機首の向きを変える速さ (rad/s)
  float bankFactor_ = 1.0f;      ///< 旋回時の傾きの強さ（1 で横加速度どおり）
  float maxBankDeg_ = 45.0f;     ///< 旋回時の傾きの上限（度）

  // --- 羽ばたき ---
  float flapFrequency_ = 2.6f;   ///< 巡航時の羽ばたき (Hz)
  float flapAmplitudeDeg_ = 34.0f; ///< 羽ばたきの振れ幅（度）
  float dihedralDeg_ = 6.0f;     ///< 翼の上反角（羽ばたきの中心）

  // --- 攻撃（羽根） ---
  float fireMinDistance_ = 8.0f;    ///< 羽根を放つ最小距離
  float fireMaxDistance_ = 38.0f;   ///< 羽根を放つ最大距離
  float fireInterval_ = 3.2f;       ///< 撃ってから次に撃てるまで（秒）
  float firstFireDelay_ = 2.0f;     ///< 動き出してから最初に撃てるまで（秒）
  float windupDuration_ = 0.75f;    ///< ため（翼を振り上げる）時間。この間に撃たれるとひるんで中断
  float throwDuration_ = 0.18f;     ///< 翼を振り下ろす時間。振り下ろしきった瞬間に羽根が出る
  float recoverDuration_ = 0.6f;    ///< 撃ったあと陣取りに戻るまで（秒）
  int featherCount_ = 5;            ///< 1 回に放つ羽根の枚数（扇状）
  float featherSpreadDeg_ = 9.0f;   ///< 隣り合う羽根の角度差
  float featherSpeed_ = 17.0f;      ///< 22m 先の自機まで約 1.3 秒。細い羽根を撃ち落とせる猶予として取った
  int featherDamage_ = 1;           ///< 羽根の命中ダメージ
  float featherLead_ = 0.5f;        ///< 自機の移動をどれだけ読むか（0..1。1 で完全な偏差撃ち）
  float featherScale_ = 1.0f;       ///< 羽根の大きさの倍率
  Chaso::Vector4 featherColor_ = {0.96f, 0.96f, 0.93f, 1.0f}; ///< 羽根の色

  // --- 見た目 ---
  Chaso::Vector4 wingColor_ = {0.62f, 0.66f, 0.72f, 1.0f};     ///< 翼（内側）と尾
  Chaso::Vector4 wingTipColor_ = {0.16f, 0.17f, 0.2f, 1.0f};   ///< 翼の先
  Chaso::Vector4 headColor_ = {0.97f, 0.97f, 0.95f, 1.0f};     ///< 頭
  Chaso::Vector4 beakColor_ = {0.98f, 0.72f, 0.16f, 1.0f};     ///< くちばし
  Chaso::Vector4 windupColor_ = {1.0f, 0.55f, 0.15f, 1.0f};    ///< ため時に明滅する色（予兆）

  // --- 実行時の状態 ---
  Machine fsm_;                 ///< 行動の状態（Wait / Approach / Windup / Throw / Recover）
  PlayerMotionTracker player_;  ///< 自機の追跡と進行方向・速度の推定
  FrameInfo frame_;             ///< 今フレームの状況（状態クラスが読む）
  std::vector<std::unique_ptr<BirdDetail::BirdPart>> parts_; ///< 生成した部位（プリミティブで代用するときだけ）
  bool partsBuilt_ = false;
  bool partsFlashing_ = false;

  Chaso::Vector3 baseScale_ = {0.45f, 0.4f, 0.95f};
  Chaso::Vector3 spawnPos_ = {0.0f, 0.0f, 0.0f};
  Chaso::Vector3 velocity_ = {0.0f, 0.0f, 0.0f};
  Chaso::Vector3 lastAccel_ = {0.0f, 0.0f, 0.0f};

  float yaw_ = 0.0f;
  float pitchUp_ = 0.0f;
  float roll_ = 0.0f;
  float flapPhase_ = 0.0f;
  float innerAngle_ = 0.0f;
  float outerAngle_ = 0.0f;
  float flapEffort_ = 0.35f;   ///< 羽ばたきの強さ（UpdateFlap が書く。モデルのクリップ選びに使う）
  float flapFreq_ = 2.6f;      ///< 羽ばたきの速さ Hz（UpdateFlap が書く。モデルの再生速度に使う）
  bool strongFlap_ = false;    ///< モデル：Flap（強）を再生中か。false なら Cruise（弱）
  /// @brief bird.glb の Flap / Cruise は 1 周 1/2.6 秒で作ってある（scripts/modelgen/models.py の BIRD_FLAP_HZ）
  static constexpr float kModelFlapHz = 2.6f;
  float windupAmount_ = 0.0f;  ///< ためで翼を振り上げている度合い 0..1
  float throwAmount_ = 0.0f;   ///< 振り下ろしの進み 0..1
  float deathSpin_ = 0.0f;
  bool splashed_ = false;

  float sideSign_ = 1.0f;
  float time_ = 0.0f;
  float fireCooldown_ = 0.0f;
  bool waterChecked_ = false;
  bool hasWater_ = false;
  float waterY_ = 0.0f;
};

// ============================================================================
// 鳥の状態クラス
// ============================================================================

/// @brief 鳥の状態の共通基底。IState に「自機を向くか」「モデルのクリップ」「撃たれたときの反応」を足したもの
/// @details 以前は本体が state_ を見て分岐していた 3 つの振る舞いを、状態クラスの仮想関数にした（ポリモーフィズム）。
class BirdEnemyScript::StateBase : public IState<BirdEnemyScript> {
public:
  /// @brief 生存中に被弾したときの反応（既定は何もしない）
  /// @param owner 鳥本体
  /// @param machine 遷移の予約に使うステートマシン
  virtual void OnHit(BirdEnemyScript &owner, Machine &machine) {
    (void)owner;
    (void)machine;
  }

  /// @brief 飛ぶ向きではなく自機の方へ機首を向けるか
  /// @return 自機を向くなら true（既定 false。速度が小さいときは本体側で別途向く）
  virtual bool FacesPlayer() const { return false; }

  /// @brief モデルで描くときに再生するクリップを決める（既定は羽ばたきの強さで Flap / Cruise）
  /// @param owner 鳥本体
  /// @param anim 鳥の AnimationComponent
  virtual void PlayModelClip(BirdEnemyScript &owner, Chaso::AnimationComponent &anim) const { owner.PlayFlightClip(anim); }
};

/// @brief ため中の状態（Windup / Throw）の共通基底
/// @details どちらも「自機の方を向く」「撃たれるとひるんで中断する」ので、ここでまとめて上書きする。
class BirdEnemyScript::ChargingState : public BirdEnemyScript::StateBase {
public:
  /// @brief ため中に撃たれるとひるんで中断する（撃たせないチャンスを作る）
  /// @param owner 鳥本体
  /// @param machine 遷移の予約に使うステートマシン
  void OnHit(BirdEnemyScript &owner, Machine &machine) override;

  /// @brief ため中は自機の方を向く
  /// @return true
  bool FacesPlayer() const override { return true; }
};

/// @brief 待機：生成地点の上空をゆったり旋回し、自機が索敵距離に入るのを待つ
class BirdEnemyScript::WaitState final : public BirdEnemyScript::StateBase {
public:
  /// @brief 旋回し、自機が索敵距離に入ったら陣取る側を決めて接近へ
  /// @param owner 鳥本体
  /// @param machine 遷移の予約に使うステートマシン
  /// @param dt 前フレームからの経過秒数
  void OnUpdate(BirdEnemyScript &owner, Machine &machine, float dt) override;

  /// @brief 状態名
  /// @return "Wait"
  const char *Name() const override { return "Wait"; }
};

/// @brief 接近：自機と一緒に動く陣取り位置を追い、撃てる条件がそろえばために入る
class BirdEnemyScript::ApproachState final : public BirdEnemyScript::StateBase {
public:
  /// @brief 陣取る位置を追い、クールダウン明けに前方・射程内・目標のそばならためへ
  /// @param owner 鳥本体
  /// @param machine 遷移の予約に使うステートマシン
  /// @param dt 前フレームからの経過秒数
  void OnUpdate(BirdEnemyScript &owner, Machine &machine, float dt) override;

  /// @brief 状態名
  /// @return "Approach"
  const char *Name() const override { return "Approach"; }
};

/// @brief ため：その場でホバリングしながら翼を振り上げ、明滅する（予兆）
class BirdEnemyScript::WindupState final : public BirdEnemyScript::ChargingState {
public:
  /// @brief ため始め：明滅用に元の色を保存する
  /// @param owner 鳥本体
  /// @param machine 未使用
  void OnEnter(BirdEnemyScript &owner, Machine &machine) override;

  /// @brief 減速・振り上げ・明滅を進め、ためきったら投擲へ
  /// @param owner 鳥本体
  /// @param machine 遷移の予約に使うステートマシン
  /// @param dt 前フレームからの経過秒数
  void OnUpdate(BirdEnemyScript &owner, Machine &machine, float dt) override;

  /// @brief ためのクリップを再生する
  /// @param owner 鳥本体
  /// @param anim 鳥の AnimationComponent
  void PlayModelClip(BirdEnemyScript &owner, Chaso::AnimationComponent &anim) const override;

  /// @brief 状態名
  /// @return "Windup"
  const char *Name() const override { return "Windup"; }

private:
  float timer_ = 0.0f; ///< ため始めてからの経過秒数
};

/// @brief 投擲：翼を一気に振り下ろし、振り下ろしきった瞬間に羽根を放つ
class BirdEnemyScript::ThrowState final : public BirdEnemyScript::ChargingState {
public:
  /// @brief 振り下ろしを進め、終わったら羽根を放って立て直しへ
  /// @param owner 鳥本体
  /// @param machine 遷移の予約に使うステートマシン
  /// @param dt 前フレームからの経過秒数
  void OnUpdate(BirdEnemyScript &owner, Machine &machine, float dt) override;

  /// @brief 振り下ろしのクリップを、振り下ろしの時間に合わせた速さで再生する
  /// @param owner 鳥本体
  /// @param anim 鳥の AnimationComponent
  void PlayModelClip(BirdEnemyScript &owner, Chaso::AnimationComponent &anim) const override;

  /// @brief 状態名
  /// @return "Throw"
  const char *Name() const override { return "Throw"; }

private:
  float timer_ = 0.0f; ///< 振り下ろし始めてからの経過秒数
};

/// @brief 立て直し：陣取る位置へ戻りながら一定時間待つ
class BirdEnemyScript::RecoverState final : public BirdEnemyScript::StateBase {
public:
  /// @brief 陣取る位置へ戻り、一定時間たったら接近へ
  /// @param owner 鳥本体
  /// @param machine 遷移の予約に使うステートマシン
  /// @param dt 前フレームからの経過秒数
  void OnUpdate(BirdEnemyScript &owner, Machine &machine, float dt) override;

  /// @brief 状態名
  /// @return "Recover"
  const char *Name() const override { return "Recover"; }

private:
  float timer_ = 0.0f; ///< 立て直し始めてからの経過秒数
};

// ---------------------------------------------------------------------------
// 状態クラスの処理（全状態クラスが完全型になってから定義する。ChangeState<次の状態> に必要）
// ---------------------------------------------------------------------------

void BirdEnemyScript::ChargingState::OnHit(BirdEnemyScript &owner, Machine &machine) {
  // ため中に撃たれるとひるんで中断（撃たせないチャンスを作る）
  if (owner.GetFlashTimer() <= 0.0f) owner.TintAll(owner.windupColor_, 0.0f);
  owner.fireCooldown_ = owner.fireInterval_ * owner.p_.flinchCooldownRatio;
  owner.velocity_.y += owner.p_.flinchHop;
  machine.ChangeState<RecoverState>();
}

void BirdEnemyScript::WaitState::OnUpdate(BirdEnemyScript &owner, Machine &machine, float dt) {
  const FrameInfo &f = owner.frame_;
  // 生成地点の上空をゆったり旋回して待つ
  const float r = owner.p_.waitCircleRadius;
  const float w = owner.p_.waitCircleFreq;
  const Chaso::Vector3 circle = {owner.spawnPos_.x + std::cos(owner.time_ * w) * r, owner.spawnPos_.y,
                              owner.spawnPos_.z + std::sin(owner.time_ * w) * r};
  owner.Steer(f.tr, circle, {0.0f, 0.0f, 0.0f}, owner.maxSpeed_ * owner.p_.waitSpeedRatio, dt);
  if (f.dist <= owner.detectDistance_) {
    machine.ChangeState<ApproachState>();
    // 陣取る側は「いま自機から見てどちらにいるか」で決める。スポナーは 2 体目以降を左右交互に
    // 出すので、同じウェーブの鳥が同じ位置に重ならない（生成位置のハッシュだと重なることがある）
    const float s = -(f.toCam.x * f.camRight.x + f.toCam.z * f.camRight.z);
    if (std::fabs(s) > owner.p_.sideDecideMin) owner.sideSign_ = (s > 0.0f) ? 1.0f : -1.0f;
    Chaso::Log::Print("[BirdEnemyScript] Detected player -> Approach");
  }
}

void BirdEnemyScript::ApproachState::OnUpdate(BirdEnemyScript &owner, Machine &machine, float dt) {
  const FrameInfo &f = owner.frame_;
  // 自機と一緒に動く目標なので、自機の速度を足して追う（足さないと常に置いていかれる）
  owner.Steer(f.tr, f.home, owner.player_.Velocity(), owner.maxSpeed_, dt);
  owner.fireCooldown_ -= dt;
  const float toHome = BirdDetail::Len(BirdDetail::Sub(f.home, f.tr->position));
  // 目標のそばまで来ていて、前方・射程内なら撃つ（横切っている途中では撃たない）
  if (owner.fireCooldown_ <= 0.0f && f.inFront && f.dist >= owner.fireMinDistance_ &&
      f.dist <= owner.fireMaxDistance_ && toHome < owner.arriveRadius_ * owner.p_.fireArriveRatio) {
    machine.ChangeState<WindupState>();
  }
}

void BirdEnemyScript::WindupState::OnEnter(BirdEnemyScript &owner, Machine &machine) {
  (void)machine;
  owner.SaveOriginalColor();
}

void BirdEnemyScript::WindupState::OnUpdate(BirdEnemyScript &owner, Machine &machine, float dt) {
  const FrameInfo &f = owner.frame_;
  // その場でホバリングしながら翼を振り上げる（予兆）。強めに減速して止まる
  const Chaso::Vector3 &camVel = owner.player_.Velocity();
  const float k = std::exp(-owner.p_.windupBrake * dt);
  owner.velocity_ = BirdDetail::Add(BirdDetail::Scale(BirdDetail::Sub(owner.velocity_, camVel), k), camVel);
  owner.Integrate(f.tr, dt);
  timer_ += dt;
  const float t = std::clamp(timer_ / (std::max)(owner.windupDuration_, kMinDuration), 0.0f, 1.0f);
  owner.windupAmount_ = 1.0f - (1.0f - t) * (1.0f - t);
  // 明滅がだんだん速くなる。被弾フラッシュ（赤）中はそちらを優先
  if (owner.GetFlashTimer() <= 0.0f) {
    const Params &p = owner.p_;
    const float blink = 0.5f + 0.5f * std::sin(timer_ * (p.blinkFreqStart + p.blinkFreqGain * t));
    owner.TintAll(owner.windupColor_, blink * (p.blinkTintMin + p.blinkTintGain * t));
  }
  if (timer_ >= owner.windupDuration_) {
    machine.ChangeState<ThrowState>();
  }
}

void BirdEnemyScript::WindupState::PlayModelClip(BirdEnemyScript &owner, Chaso::AnimationComponent &anim) const {
  (void)owner;
  anim.speed = 1.0f;
  anim.PlayClip("Windup", kWindupClipBlend);
}

void BirdEnemyScript::ThrowState::OnUpdate(BirdEnemyScript &owner, Machine &machine, float dt) {
  const FrameInfo &f = owner.frame_;
  // 翼を一気に振り下ろす。振り下ろしきった瞬間に羽根が出る
  owner.Integrate(f.tr, dt);
  timer_ += dt;
  owner.windupAmount_ = 1.0f;
  owner.throwAmount_ = std::clamp(timer_ / (std::max)(owner.throwDuration_, kMinDuration), 0.0f, 1.0f);
  if (timer_ >= owner.throwDuration_) {
    if (owner.GetFlashTimer() <= 0.0f) owner.TintAll(owner.windupColor_, 0.0f);
    owner.ThrowFeathers(f.scene, *f.tr, f.camTr->position);
    // 反動で少し浮き上がって後ろへ下がる
    const Chaso::Vector3 back = BirdDetail::Normalize({-f.toCam.x, 0.0f, -f.toCam.z});
    owner.velocity_ = BirdDetail::Add(owner.velocity_, {back.x * owner.p_.recoilBack, owner.p_.recoilUp, back.z * owner.p_.recoilBack});
    if (owner.swapSideAfterFire_) owner.sideSign_ = -owner.sideSign_;
    owner.fireCooldown_ = owner.fireInterval_;
    machine.ChangeState<RecoverState>();
  }
}

void BirdEnemyScript::ThrowState::PlayModelClip(BirdEnemyScript &owner, Chaso::AnimationComponent &anim) const {
  // kModelThrowSec（0.18 秒）で作ったクリップを振り下ろしの時間に合わせる。ためから間を空けずに切り替える
  anim.speed = kModelThrowSec / (std::max)(owner.throwDuration_, kMinDuration);
  anim.PlayClip("Throw", kThrowClipBlend);
}

void BirdEnemyScript::RecoverState::OnUpdate(BirdEnemyScript &owner, Machine &machine, float dt) {
  const FrameInfo &f = owner.frame_;
  // 陣取る位置へ戻りながら一定時間待ち、接近状態へ戻る
  owner.Steer(f.tr, f.home, owner.player_.Velocity(), owner.maxSpeed_, dt);
  timer_ += dt;
  if (timer_ >= owner.recoverDuration_) machine.ChangeState<ApproachState>();
}

// ---------------------------------------------------------------------------
// 本体の処理のうち、状態クラスに触れるもの
// ---------------------------------------------------------------------------

void BirdEnemyScript::OnCreate() {
  EnemyBaseScript::OnCreate();
  // 空中の敵なので、撃破時の泡（水中向けの演出）は出さない。代わりに羽毛を散らす
  SetSpawnDeathBubbles(false);
  // データ側で指定されていなければ鳥の既定値を使う
  SetDefaultHp(kDefaultHp);
  SetDefaultDeathDuration(kDefaultDeathDuration);

  // モデルで描くときは部位を作らず、クリップで羽ばたかせる（並びは bird.glb のアニメーション順）
  SetupModelClips({{"Flap", "", 0, true, 1.0f},
                   {"Cruise", "", 1, true, 1.0f},
                   {"Windup", "", 2, true, 1.0f},
                   {"Throw", "", 3, false, 1.0f},
                   {"Fall", "", 4, true, 1.0f},
                   {"Float", "", 5, true, 1.0f}},
                  "Flap");

  // 初期状態は待機
  fsm_.ChangeState<WaitState>();
  fsm_.ApplyPending(*this);
  if (auto *tr = GetComponent<Chaso::TransformComponent>()) {
    baseScale_ = tr->scale;
    spawnPos_ = tr->position;
    yaw_ = tr->rotation.y;
    // 左右どちらに陣取るか・羽ばたきの位相は生成位置で決める（同じウェーブの個体がそろわないように）
    sideSign_ = (std::fmod(std::fabs(tr->position.x * kSideHashX + tr->position.z * kSideHashZ), 2.0f) < 1.0f) ? 1.0f : -1.0f;
    flapPhase_ = std::fmod(std::fabs(tr->position.x * kPhaseHashX + tr->position.z * kPhaseHashZ), 2.0f * BirdDetail::kPi);
  }
  fireCooldown_ = firstFireDelay_;
}

void BirdEnemyScript::OnDamaged(int damage) {
  (void)damage;
  // 被弾のたびに羽毛を散らす（撃ち落とされたときは多めに）
  if (Chaso::Entity *self = GetEntity()) {
    if (auto *tr = self->GetComponent<Chaso::TransformComponent>()) {
      BirdDetail::SpawnFeatherPuff(GetScene(), GetSceneContext(), tr->position, IsDefeated() ? kDefeatPuffCount : kHitPuffCount,
                                   (std::max)(baseScale_.z, kPuffMinBodyScale) * kPuffBodyRatio, kHitPuffColor);
    }
  }
  // 撃ち落とされたときの錐もみは OnEnemyDefeated で準備済み
  if (IsDefeated()) return;
  // 撃たれたときの反応は状態ごとに違うので、現在の状態クラスに任せる（本体は状態を判定しない）。
  // 以前は被弾した瞬間に状態が切り替わっていたので、予約した遷移もすぐ反映する。
  if (StateBase *state = fsm_.As<StateBase>()) {
    state->OnHit(*this, fsm_);
    fsm_.ApplyPending(*this);
  }
}

void BirdEnemyScript::UpdateAttitude(const Chaso::Vector3 &toCam, float dt) {
  const float horiz = std::sqrt(velocity_.x * velocity_.x + velocity_.z * velocity_.z);
  // ため・投擲中（状態クラスが FacesPlayer で答える）か、ほぼ止まっているなら自機の方を向く
  const StateBase *state = fsm_.As<StateBase>();
  const bool facePlayer = (state && state->FacesPlayer()) || horiz < p_.hoverSpeed;

  // 機首方位：飛んでいる向き。ため・ホバリング中は自機の方
  float targetYaw = yaw_;
  if (facePlayer) targetYaw = std::atan2(toCam.x, toCam.z);
  else targetYaw = std::atan2(velocity_.x, velocity_.z);
  const float dy = BirdDetail::WrapAngle(targetYaw - yaw_);
  const float step = turnRate_ * dt;
  yaw_ = BirdDetail::WrapAngle(yaw_ + std::clamp(dy, -step, step));

  // ピッチ：上昇・下降に合わせる。ためでは胸を張って機首を上げる
  float targetPitch = std::atan2(velocity_.y, (std::max)(horiz, kPitchMinHorizSpeed));
  targetPitch = std::clamp(targetPitch, -p_.maxPitchDeg * BirdDetail::kDeg, p_.maxPitchDeg * BirdDetail::kDeg);
  targetPitch += windupAmount_ * (1.0f - throwAmount_) * p_.windupPitchDeg * BirdDetail::kDeg;
  pitchUp_ += (targetPitch - pitchUp_) * (std::min)(1.0f, dt * p_.pitchRate);

  // バンク：横向きの加速度ぶん傾ける（右へ曲がるときは右翼が下がる＝負のロール）
  float targetRoll = 0.0f;
  if (!facePlayer) {
    const Chaso::Vector3 right = {std::cos(yaw_), 0.0f, -std::sin(yaw_)};
    const float lat = lastAccel_.x * right.x + lastAccel_.z * right.z;
    targetRoll = -std::atan(lat / kGravity) * bankFactor_;
  }
  const float maxBank = maxBankDeg_ * BirdDetail::kDeg;
  targetRoll = std::clamp(targetRoll, -maxBank, maxBank);
  roll_ += (targetRoll - roll_) * (std::min)(1.0f, dt * p_.rollRate);
}

void BirdEnemyScript::UpdateModelClip() {
  Chaso::AnimationComponent *anim = ModelAnimation();
  if (!anim) return;
  // どのクリップを再生するかは状態クラスが決める（ため・投擲は専用、それ以外は羽ばたき）
  if (const StateBase *state = fsm_.As<StateBase>()) {
    state->PlayModelClip(*this, *anim);
  } else {
    PlayFlightClip(*anim);
  }
}

REGISTER_SCRIPT(BirdEnemyScript)
