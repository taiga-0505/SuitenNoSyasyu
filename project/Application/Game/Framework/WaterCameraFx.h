#pragma once
#include "Common/EngineConfig.h"
#include "Common/Log/Log.h"
#include "ECS/CameraComponent.h"
#include "ECS/Entity.h"
#include "ECS/GPUParticleComponent.h"
#include "ECS/TransformComponent.h"
#include "ECS/WaterComponent.h"
#include "Engine/Render/RenderContext.h"
#include "Graphics/PostProcess/PostProcess.h"
#include "Particle/GPUParticle.h"
#include "RenderCommon.h"
#include "Scene.h"
#include "Game/Framework/UnderwaterLook.h"
#include "Game/Framework/ExposureFlash.h"
#include "Game/Framework/StateMachine.h"
#include "Common/Tween/Easing.h"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <cmath>
#include <memory>

#if RC_ENABLE_IMGUI
#include "imgui/imgui.h"
#endif

/// @brief 真上視点のカメラを「水へ飛び込ませる」「深海から浮上させる」共通処理
/// @details Title（スタート時の飛び込み / 入場時の浮上）と Result（もう一度・タイトルへ の
///          飛び込み）が同じ動きを使う。シーン遷移の要求はスクリプトの持ち物
///          （ScriptableEntity::RequestSceneChange）なので、ここではカメラと画面効果だけを扱い、
///          「暗くなりきった（IsDone）」ことを呼び出し側へ知らせる。
///
///          水中の色は UnderwaterLook（Game と共通）で決めるので、飛び込みで暗くなりきった画と
///          次のシーンの浮上開始の画がつながる。
namespace WaterCameraFx {

// ------------------------------------------------------------------
// 小物
// ------------------------------------------------------------------

/// @brief smoothstep（3t^2 - 2t^3）。両端でなめらかに止まる S 字カーブ
/// @param t 進行度（0〜1 に丸める）
/// @return 0〜1
inline float Smooth01(float t) {
  t = std::clamp(t, 0.0f, 1.0f);
  return t * t * (3.0f - 2.0f * t);
}
/// @brief 1 - (1-u)^k（最初は速く、終わりに向かって減速）
/// @param u 進行度（0〜1 に丸める）
/// @param k 指数（0.1 未満は 0.1 に丸める。大きいほど序盤が速い）
/// @return 0〜1
inline float EaseOutPow(float u, float k) {
  u = std::clamp(u, 0.0f, 1.0f);
  return 1.0f - std::pow(1.0f - u, (std::max)(k, 0.1f));
}

/// @brief シーンのメインカメラ（CameraComponent::isMain）を探す
/// @param scene 探すシーン（nullptr なら nullptr を返す）
/// @return TransformComponent も持つメインカメラのエンティティ。見つからなければ nullptr
inline std::shared_ptr<Chaso::Entity> FindMainCamera(Chaso::Scene *scene) {
  if (!scene) return nullptr;
  for (const auto &e : scene->GetEntities()) {
    if (!e) continue;
    auto *cam = e->GetComponent<Chaso::CameraComponent>();
    if (cam && cam->isMain && e->GetComponent<Chaso::TransformComponent>()) return e;
  }
  return nullptr;
}

/// @brief シーンの水面の高さを探す（見つかったかどうかも返す版）
/// @param scene 探すシーン
/// @param outY  見つかった水面の高さの格納先（Transform が無ければ 0）
/// @return WaterComponent を持つエンティティが見つかれば true
inline bool TryFindWaterY(Chaso::Scene *scene, float &outY) {
  if (!scene) return false;
  for (const auto &e : scene->GetEntities()) {
    if (!e || !e->GetComponent<Chaso::WaterComponent>()) continue;
    auto *tr = e->GetComponent<Chaso::TransformComponent>();
    outY = tr ? tr->position.y : 0.0f;
    return true;
  }
  return false;
}

/// @brief シーンの水面の高さを探す
/// @param scene 探すシーン（nullptr なら 0 を返す）
/// @return 最初に見つかった WaterComponent の Transform.y。無ければ 0
inline float FindWaterY(Chaso::Scene *scene) {
  float y = 0.0f;
  TryFindWaterY(scene, y);
  return y;
}

// 水面を出入りするときのレンズ演出（RailShooterController と同じ値）
inline constexpr float kRadialBlurDuration = 0.45f; ///< ラジアルブラーの長さ（秒。radialScale 1 のとき）
inline constexpr float kRadialBlurMaxWidth = 0.035f; ///< ラジアルブラーの最大幅（radialScale 1 のとき）
inline constexpr float kDropletDuration = 3.4f;     ///< レンズ水滴が消えきるまで（秒。水膜が引いて水滴が流れ出るまで）
inline constexpr float kDropletFadeTail = 0.35f;    ///< 残り時間がこの割合を切ってから水を痩せさせて消す
inline constexpr float kDropletDistortion = 0.06f;  ///< レンズ水滴の歪み量
inline constexpr float kDropletScale = 1.5f;        ///< レンズ水滴の大きさ
inline constexpr float kDropletDrainTime = 0.35f;   ///< 遷移の直前に残った水滴を消しきるまで（秒。粒ごとに時間差で消える）

/// @brief ラジアルブラー・レンズ水滴・露出フラッシュの減衰を管理する
/// @details 残り時間などの内部状態は Trigger / Update / Clear の組でしか整合が取れないので、
///          メンバは private にして操作だけを公開する（カプセル化）。
class LensFx {
public:
  /// @brief 水面を出入りした瞬間のレンズ演出を一式開始する
  /// @param pp           対象の PostProcess（nullptr なら何もしない）
  /// @param radialScale  ラジアルブラーの強さと長さの倍率
  /// @param dropletSpeed 負で潜水（水面ライン＋気泡）、正で浮上（水膜＋水滴）。大きさは流れる速さ
  /// @param flashEv      露出フラッシュのピーク（EV。負で暗く、正で白く。0 で無し）
  /// @param flashDuration 露出フラッシュの長さ（秒）
  void Trigger(Chaso::PostProcess *pp, float radialScale, float dropletSpeed,
               float flashEv = 0.0f, float flashDuration = 0.0f) {
    if (!pp) return;
    flash.Trigger(pp, flashEv, flashDuration);
    radialMax = kRadialBlurMaxWidth * radialScale;
    radialTimer = kRadialBlurDuration * radialScale;
    pp->AddEffect(Chaso::PostEffectType::RadialBlur);
    pp->SetRadialBlurCenter(0.5f, 0.5f);
    pp->SetRadialBlurWidth(radialMax);

    dropletTimer = kDropletDuration;
    dropletDraining = false;
    pp->SetScreenDropletsIntensity(1.0f);
    pp->SetScreenDropletsSpeed(dropletSpeed);
    pp->SetScreenDropletsDistortion(kDropletDistortion);
    pp->SetScreenDropletsScale(kDropletScale);
    pp->TriggerScreenDroplets(dropletSpeed < 0.0f ? Chaso::ScreenDropletSim::Mode::Dive
                                                  : Chaso::ScreenDropletSim::Mode::Surface);
  }

  /// @brief 残っているレンズ水滴を seconds 秒以内に消しきる（遷移の直前に呼ぶ。毎フレーム呼んでもよい）
  /// @details タイマーを縮めて強度を落とすと全粒が同時に消えて見えるので、
  ///          強度は保ったまま水滴側に「粒ごとに時間差で痩せて消える」よう指示する。
  /// @param pp      対象の PostProcess（nullptr なら何もしない）
  /// @param seconds 消えきるまでの秒数
  void DrainDroplets(Chaso::PostProcess *pp, float seconds) {
    if (!pp || dropletTimer <= 0.0f || dropletDraining) return;
    pp->DrainScreenDroplets(seconds); // 強度は今の値のまま（戻すと消えた粒が復活する）
    dropletDraining = true;
    dropletTimer = (std::min)(dropletTimer, seconds + 0.05f);
  }

  /// @brief 各効果の残り時間を進めて減衰させ、終わったものはスタックから外す（毎フレーム呼ぶ）
  /// @param pp 対象の PostProcess（nullptr なら何もしない）
  /// @param dt 経過時間（秒）
  void Update(Chaso::PostProcess *pp, float dt) {
    if (!pp) return;
    flash.Update(pp, dt);
    // ラジアルブラー：残り時間の割合の 2 乗で幅を絞る。
    // 全体の長さは Trigger の radialScale 倍なので、radialMax / kRadialBlurMaxWidth からその倍率を復元して割る
    if (radialTimer > 0.0f) {
      radialTimer -= dt;
      if (radialTimer <= 0.0f) {
        radialTimer = 0.0f;
        pp->RemoveEffect(Chaso::PostEffectType::RadialBlur);
      } else {
        const float p = radialTimer / (kRadialBlurDuration * (radialMax / kRadialBlurMaxWidth));
        pp->SetRadialBlurWidth(radialMax * p * p);
      }
    }
    // レンズ水滴：流れている間は保ち、最後の kDropletFadeTail で水を痩せさせて消す
    if (dropletTimer > 0.0f) {
      dropletTimer -= dt;
      if (dropletTimer <= 0.0f) {
        dropletTimer = 0.0f;
        dropletDraining = false;
        pp->RemoveEffect(Chaso::PostEffectType::ScreenDroplets);
      } else if (!dropletDraining) {
        // 強度は粒ごとの閾値で効くので、下げていくと残った粒が 1 粒ずつ消えていく
        const float x = (std::min)(1.0f, dropletTimer / (kDropletDuration * kDropletFadeTail));
        pp->SetScreenDropletsIntensity(x * x * (3.0f - 2.0f * x));
      }
    }
  }

  /// @brief いずれかの効果がまだ残っているか
  /// @return ラジアルブラー・水滴・露出フラッシュのどれかが動作中なら true
  bool Active() const { return radialTimer > 0.0f || dropletTimer > 0.0f || flash.Active(); }

  /// @brief すべての効果を即座に止めてスタックから外す
  /// @param pp 対象の PostProcess（nullptr でもタイマーはリセットする）
  void Clear(Chaso::PostProcess *pp) {
    flash.Clear(pp);
    if (pp) {
      pp->RemoveEffect(Chaso::PostEffectType::RadialBlur);
      pp->RemoveEffect(Chaso::PostEffectType::ScreenDroplets);
    }
    radialTimer = dropletTimer = 0.0f;
    dropletDraining = false;
  }

private:
  float radialTimer = 0.0f;              ///< ラジアルブラーの残り時間（秒）
  float radialMax = kRadialBlurMaxWidth; ///< 今回のラジアルブラーの最大幅
  float dropletTimer = 0.0f;             ///< レンズ水滴の残り時間（秒）
  bool dropletDraining = false;          ///< Drain 中か（強度は 1 のまま、水滴側が時間差で消えていく）
  ExposureFlash flash;                   ///< 出入水の露出フラッシュ
};

// ------------------------------------------------------------------
// 泡（GPU パーティクル）
// ------------------------------------------------------------------

/// @brief カメラの前方から昇る泡。GPU パーティクルは水面で消えないので、
///        射出点は常に水面から kMinDepth より下に抑え、寿命も昇りきらない長さにしてある。
class Bubbles {
public:
  static constexpr uint32_t kEmitPerFrame = 5; ///< 演出中の 1 フレームあたりの射出数
  static constexpr float kMinDepth = 7.0f;  ///< 射出ボックス上端を水面からこの深さより下に保つ
  static constexpr float kBoxHalfH = 2.0f;  ///< 射出ボックスの高さの半分（m）

  /// @brief エミッタを作る（初期化で一瞬止まるので、演出の直前ではなく OnCreate で呼ぶ）
  /// @param scene エミッタを作るシーン（nullptr なら何もしない）
  /// @param name  作るエンティティの名前
  /// @note 既にエミッタを持っている場合は何もしない。作った直後は射出数 0。
  void Spawn(Chaso::Scene *scene, const std::string &name) {
    if (!scene || !entity_.expired()) return;
    auto e = scene->CreateEntity(name);
    auto &tr = e->AddComponent<Chaso::TransformComponent>();
    tr.position = {0.0f, -200.0f, 0.0f}; // 使うまでは画面外
    auto &gpu = e->AddComponent<Chaso::GPUParticleComponent>();
    if (auto *ps = gpu.particleSystem.get()) {
      ps->SetPipelinePrefix("gpu_particle_bubble");
      ps->SetParticleType(Chaso::ParticleType::Default); // EmitParticle.CS：形状・速度・寿命・色を全部使う
      ps->SetBlendMode(Chaso::kBlendModeNormal);
      ps->SetMaxParticles(1024);
      ps->SetEmitCount(0);
      ps->emitterShape_ = Chaso::EmitterShape::Box;
      // 奥行きを薄くしてカメラの至近に湧かないようにする（至近の泡は画面いっぱいの玉になる）
      ps->shapeBoxSize_ = {12.0f, kBoxHalfH * 2.0f, 6.0f};
      // 速度は 1 フレームあたりの移動量（UpdateParticle.CS は translate += velocity）
      ps->baseVelocity_ = {0.0f, 0.045f, 0.0f}; // ≒ 2.7 m/s で上昇
      ps->velocityVariance_ = 0.015f;
      ps->gravity_ = 0.0f;
      // 最長 2.2s × 2.7m/s ≒ 6m < kMinDepth。水面から飛び出さない
      ps->minLifeTime_ = 1.2f;
      ps->maxLifeTime_ = 2.2f;
      ps->minScale_ = 0.06f;
      ps->maxScale_ = 0.2f;
      ps->startColor_ = {0.85f, 0.95f, 1.0f, 0.75f};
      ps->endColor_ = {0.85f, 0.95f, 1.0f, 0.0f};
    }
    scene->InitDynamicEntityRuntime(*e);
    entity_ = e;
  }

  /// @brief 1 フレームあたりの射出数を設定する（0 で止める）
  /// @param perFrame 射出数
  void SetEmission(uint32_t perFrame) {
    auto e = entity_.lock();
    if (!e) return;
    if (auto *gpu = e->GetComponent<Chaso::GPUParticleComponent>()) {
      if (gpu->particleSystem) gpu->particleSystem->SetEmitCount(perFrame);
    }
  }

  /// @brief カメラの見ている方向の少し先・少し下へエミッタを置く
  /// @param cam    追従するカメラの Transform
  /// @param waterY 水面のワールド Y（エミッタをこれより kMinDepth 以上下に保つ）
  void Follow(const Chaso::TransformComponent &cam, float waterY) {
    auto e = entity_.lock();
    if (!e) return;
    auto *tr = e->GetComponent<Chaso::TransformComponent>();
    if (!tr) return;
    // rotation.x = +π/2 で真下、0 で +Z、負で見上げ
    const float rx = cam.rotation.x;
    const Chaso::Vector3 fwd = {0.0f, -std::sin(rx), std::cos(rx)};
    // 前方 8m・下へ 3m に置き、泡が水面から飛び出さないよう高さに上限を掛ける
    float y = cam.position.y + fwd.y * 8.0f - 3.0f;
    y = (std::min)(y, waterY - kMinDepth - kBoxHalfH);
    tr->position = {cam.position.x + fwd.x * 8.0f, y, cam.position.z + fwd.z * 8.0f};
  }

  /// @brief エミッタのエンティティを破棄する
  void Destroy() {
    if (auto e = entity_.lock()) e->Destroy();
    entity_.reset();
  }

private:
  std::weak_ptr<Chaso::Entity> entity_; ///< エミッタのエンティティ
};

/// @brief 最後の息。カメラのすぐ前・少し下（口のあたり）から大きめの泡を吐き出す
/// @details 力尽きて沈む途中に 1 回だけ使う（DeathSinkScript）。
///          沈む速さ（初速で 20m/s 近い）に対して泡の上昇（数 m/s）が遅すぎるため、
///          ワールドに置いたまま昇らせると、画面からは一瞬で上へ吹き飛んで見えなくなる。
///          そこで射出のたびにカメラの今の移動量を泡の速度へ足し（速度の継承）、
///          さらにカメラの減速ぶんを毎フレーム重力（負＝上向き）として全部の泡に掛けて、
///          カメラから見て一定の速さでゆっくり昇っていくようにしている
///          （重力を掛けないと、減速するカメラに泡が追い越されて「落ちていく」ように見える）。
///          GPU パーティクルは水面で消えないので、ワールドでの上昇速度と深さから寿命を決め、
///          水面に届く前に消えるようにしてある（沈んでいる間は泡も下へ動くので、まず届かない）。
class BreathBurst {
public:
  static constexpr float kRelativeRise = 0.03f; ///< カメラから見た上昇速度（1 フレームあたり。60fps で ≒ 1.8 m/s）
  static constexpr float kMaxLife = 1.5f;       ///< 寿命の上限（秒）
  static constexpr float kMaxGravity = 60.0f;   ///< 重力の補正の上限（シーンの巻き戻しなどで跳ねないように）
  static constexpr float kSurfaceMargin = 1.0f; ///< 水面からこの距離（m）手前で消えきるようにする
  static constexpr float kMouthAhead = 1.6f;    ///< 口元：視線の何 m 先か
  static constexpr float kMouthDown = 0.45f;    ///< 口元：視点から何 m 下か

  /// @brief エミッタを作る（初期化で一瞬止まるので、演出の直前ではなく OnCreate で呼ぶ）
  /// @param scene エミッタを作るシーン（nullptr なら何もしない）
  /// @param name  作るエンティティの名前
  /// @note 既にエミッタを持っている場合は何もしない。作った直後は射出数 0。
  void Spawn(Chaso::Scene *scene, const std::string &name) {
    if (!scene || !entity_.expired()) return;
    auto e = scene->CreateEntity(name);
    auto &tr = e->AddComponent<Chaso::TransformComponent>();
    tr.position = {0.0f, -200.0f, 0.0f}; // 使うまでは画面外
    auto &gpu = e->AddComponent<Chaso::GPUParticleComponent>();
    if (auto *ps = gpu.particleSystem.get()) {
      ps->SetPipelinePrefix("gpu_particle_bubble");
      ps->SetParticleType(Chaso::ParticleType::Default);
      ps->SetBlendMode(Chaso::kBlendModeNormal);
      ps->SetMaxParticles(512);
      ps->SetEmitCount(0);
      ps->emitterShape_ = Chaso::EmitterShape::Sphere;
      ps->shapeRadius_ = 0.35f;            // 口元から一塊で出る
      ps->baseVelocity_ = {0.0f, kRelativeRise, 0.0f};
      ps->velocityVariance_ = 0.012f;      // 少しばらけて揺れながら昇る
      ps->gravity_ = 0.0f;
      ps->minLifeTime_ = kMaxLife * 0.6f;
      ps->maxLifeTime_ = kMaxLife;
      ps->minScale_ = 0.05f;               // 至近なので小さめでも大きく見える
      ps->maxScale_ = 0.26f;
      ps->startColor_ = {0.92f, 0.98f, 1.0f, 0.9f};
      ps->endColor_ = {0.92f, 0.98f, 1.0f, 0.0f};
    }
    scene->InitDynamicEntityRuntime(*e);
    entity_ = e;
  }

  /// @brief 吐き出す（以後 Update で射出数を時間とともに落としていく）
  /// @param burstCount 吐き出しの 1 フレームあたりの射出数
  /// @param burstTime  吐き出しの長さ（秒）
  /// @param trailTime  吐いたあとにゴボゴボと漏れ続ける長さ（秒。射出数は吐き出しの 1/5）
  void Trigger(uint32_t burstCount, float burstTime, float trailTime) {
    burstCount_ = (std::max)(burstCount, 1u);
    burstTime_ = (std::max)(burstTime, 0.0f);
    trailTime_ = (std::max)(trailTime, 0.0f);
    t_ = 0.0f;
    active_ = true;
  }

  /// @brief 毎フレーム呼ぶ（吐いていない間も、カメラの移動量を測るために呼ぶ）
  /// @param cam    追従するカメラの Transform
  /// @param waterY 水面のワールド Y
  /// @param dt     経過時間（秒）
  void Update(const Chaso::TransformComponent &cam, float waterY, float dt) {
    // カメラの 1 フレームあたりの移動量（パーティクルの速度は 1 フレームあたりの移動量）
    Chaso::Vector3 camStep = {0.0f, 0.0f, 0.0f};
    if (hasPrev_) {
      camStep = {cam.position.x - prevCam_.x, cam.position.y - prevCam_.y, cam.position.z - prevCam_.z};
    }
    const float stepChangeY = hasPrevStep_ ? camStep.y - prevStepY_ : 0.0f;
    prevCam_ = cam.position;
    prevStepY_ = camStep.y;
    hasPrevStep_ = hasPrev_;
    hasPrev_ = true;
    if (dt <= 0.0f) return;
    if (!active_ && aliveT_ <= 0.0f) return;

    auto e = entity_.lock();
    if (!e) { active_ = false; aliveT_ = 0.0f; return; }
    auto *tr = e->GetComponent<Chaso::TransformComponent>();
    auto *gpu = e->GetComponent<Chaso::GPUParticleComponent>();
    Chaso::GPUParticle *ps = gpu ? gpu->particleSystem.get() : nullptr;
    if (!tr || !ps) { active_ = false; aliveT_ = 0.0f; return; }

    // カメラの減速（移動量の変化）を、泡全体への重力として掛ける。
    // UpdateParticle.CS は velocity.y -= gravity * dt なので、変化量 stepChangeY を足すには
    // gravity = -stepChangeY / dt。最後に吐いた泡が消えきるまで続ける。
    aliveT_ -= dt;
    if (aliveT_ > 0.0f) {
      ps->gravity_ = std::clamp(-stepChangeY / dt, -kMaxGravity, kMaxGravity);
    } else {
      ps->gravity_ = 0.0f;
    }
    if (!active_) return;

    // 口元：視線の少し先・少し下（rotation.x は +π/2 で真下、負で見上げ。y はヨー）
    const float rx = cam.rotation.x, ry = cam.rotation.y;
    const Chaso::Vector3 fwd = {std::sin(ry) * std::cos(rx), -std::sin(rx), std::cos(ry) * std::cos(rx)};
    tr->position = {cam.position.x + fwd.x * kMouthAhead,
                    cam.position.y + fwd.y * kMouthAhead - kMouthDown,
                    cam.position.z + fwd.z * kMouthAhead};

    // 速度の継承：カメラと一緒に動きつつ、カメラから見て kRelativeRise で昇る
    ps->baseVelocity_ = {camStep.x, camStep.y + kRelativeRise, camStep.z};

    // 寿命：ワールドで上へ動いているときだけ、水面に届く前に消えるよう縮める
    const float depth = waterY - tr->position.y;
    const float upPerSec = (std::max)(ps->baseVelocity_.y, 0.0f) / dt;
    float life = kMaxLife;
    if (upPerSec > 0.01f) life = (std::min)(life, (depth - kSurfaceMargin) / upPerSec);
    if (life < 0.3f) { // 浅すぎる：吐いても水面から飛び出すだけなので出さない
      Stop(*ps);
      return;
    }
    ps->maxLifeTime_ = life;
    ps->minLifeTime_ = life * 0.6f;

    t_ += dt;
    if (t_ <= burstTime_) {
      ps->SetEmitCount(burstCount_);
    } else if (t_ <= burstTime_ + trailTime_) {
      ps->SetEmitCount((std::max)(burstCount_ / 5u, 1u));
    } else {
      Stop(*ps);
      return;
    }
    aliveT_ = life + dt; // 今フレームに吐いた泡が消えきるまで重力の補正を続ける
  }

  /// @brief エミッタのエンティティを破棄する
  void Destroy() {
    if (auto e = entity_.lock()) e->Destroy();
    entity_.reset();
    active_ = false;
    aliveT_ = 0.0f;
    hasPrev_ = false;
    hasPrevStep_ = false;
  }

private:
  /// @brief 射出を止める
  /// @param ps 対象のパーティクルシステム
  void Stop(Chaso::GPUParticle &ps) {
    ps.SetEmitCount(0);
    active_ = false;
  }

  std::weak_ptr<Chaso::Entity> entity_; ///< エミッタのエンティティ
  uint32_t burstCount_ = 0;      ///< 吐き出しの射出数
  float burstTime_ = 0.0f;       ///< 吐き出しの長さ（秒）
  float trailTime_ = 0.0f;       ///< 漏れの長さ（秒）
  float t_ = 0.0f;               ///< 吐き始めてからの経過（秒）
  bool active_ = false;          ///< 出している最中か
  float aliveT_ = 0.0f;          ///< 吐いた泡がまだ残っている見込みの秒数（重力の補正を続ける）
  Chaso::Vector3 prevCam_{};        ///< 前フレームのカメラ位置（移動量を測る）
  float prevStepY_ = 0.0f;       ///< 前フレームのカメラの縦の移動量（減速を測る）
  bool hasPrev_ = false;         ///< prevCam_ が有効か
  bool hasPrevStep_ = false;     ///< prevStepY_ が有効か
};

// ------------------------------------------------------------------
// カメラ演出の共通基底
// ------------------------------------------------------------------

/// @brief カメラ演出（飛び込み / 浮上 / 降下 / 跳ね上がり）の共通基底
/// @details 4 つの演出は「Begin で開始 → 毎フレーム Update → IsActive が false になったら終わり」という
///          同じ形をしている。そこで、
///            ・Update の流れ（Begin 前なら何もしない → 1 フレーム進める）を基底で固定し、
///              演出ごとに違う中身だけを派生の Step で差し替える（Template Method / NVI）
///            ・動かすカメラの参照と「今の段階に入ってからの経過時間」を基底で持つ
///          ようにした。呼び出し側は CameraSequence& 経由で、演出の種類を問わず進められる。
///          Begin の引数（必要な調整値）と End の意味は演出ごとに違うので、基底には入れていない（is-a を崩さないため）。
class CameraSequence {
public:
  virtual ~CameraSequence() = default;

  /// @brief 1 フレーム進める（毎フレーム呼ぶ）
  /// @details Template Method：開始前（IsRunning が false）は何もしない、という共通の流れを基底で固定し、
  ///          演出ごとの処理は派生の Step に任せる。
  /// @param dt 経過時間（秒）
  /// @return カメラが消えていたら false（呼び出し側は演出を諦める）
  bool Update(float dt) {
    if (!IsRunning()) return true;
    return Step(dt);
  }

  /// @brief 演出中か（画面効果の後始末を含むかは演出ごとの定義に従う）
  /// @return 動作中なら true
  virtual bool IsActive() const = 0;

  /// @brief 今の段階の名前（ログ・デバッグ表示用）
  /// @return 小文字の段階名。動作していなければ "none"
  virtual const char *PhaseName() const = 0;

protected:
  CameraSequence() = default;
  CameraSequence(const CameraSequence &) = default;
  CameraSequence &operator=(const CameraSequence &) = default;
  CameraSequence(CameraSequence &&) = default;
  CameraSequence &operator=(CameraSequence &&) = default;

  /// @brief 動かすカメラを覚える
  /// @param cam カメラのエンティティ
  void BindCamera(const std::shared_ptr<Chaso::Entity> &cam) { camera_ = cam; }
  /// @brief 動かすカメラを取り出す
  /// @return カメラのエンティティ（消えていたら nullptr）
  std::shared_ptr<Chaso::Entity> LockCamera() const { return camera_.lock(); }

  /// @brief 今の段階に入ってからの経過時間
  /// @return 経過時間（秒）
  float PhaseTime() const { return phaseTime_; }
  /// @brief 段階の経過時間を進める
  /// @param dt 経過時間（秒）
  void AdvancePhaseTime(float dt) { phaseTime_ += dt; }
  /// @brief 段階の経過時間を 0 に戻す（段階に入った瞬間に呼ぶ）
  void ResetPhaseTime() { phaseTime_ = 0.0f; }

private:
  /// @brief Update の対象か（Begin 済みで、必要な参照がそろっているか）
  /// @return 進めてよいなら true
  virtual bool IsRunning() const = 0;
  /// @brief 演出ごとの 1 フレームぶんの処理
  /// @param dt 経過時間（秒）
  /// @return カメラが消えていたら false
  virtual bool Step(float dt) = 0;

  std::weak_ptr<Chaso::Entity> camera_; ///< 動かすカメラ
  float phaseTime_ = 0.0f;       ///< 今の段階に入ってからの経過時間（秒）
};

// ------------------------------------------------------------------
// 飛び込み
// ------------------------------------------------------------------

/// @brief 飛び込みの調整値（JSON キーは "dive*"。Title / Result 共通）
struct DiveParams {
  bool enabled = true;        ///< 飛び込み演出を使うか
  float anticipation = 0.35f; ///< ため（秒）
  float lift = 1.5f;          ///< ための持ち上がり（m）
  float plunge = 0.85f;       ///< 水面までの落下（秒）
  float fovBoost = 1.35f;     ///< 落下中の画角の広がり（倍率）
  float sink = 1.7f;          ///< 着水から depth まで沈む時間（秒）
  float depth = 30.0f;        ///< 沈む深さ（m）。UnderwaterLook の deepDepth より深くしておく
  float lookUpPitch = -0.45f; ///< 沈みながら向く角度（rad。負で見上げ）
  float tilt = 0.9f;          ///< 真下向き → lookUpPitch にかける時間（秒）
  float surfaceBlend = 0.25f; ///< 着水後、水中エフェクトが掛かりきるまで（秒）
  bool bubbles = true;        ///< 着水後に泡を出すか

  /// @brief 調整値を JSON へ書き込む（"dive*" キー）
  /// @param j 書き込み先の JSON（呼び出し側の Serialize 用オブジェクト）
  void WriteJson(nlohmann::json &j) const {
    j["diveEnabled"] = enabled;
    j["diveAnticipation"] = anticipation;
    j["diveLift"] = lift;
    j["divePlunge"] = plunge;
    j["diveFovBoost"] = fovBoost;
    j["diveSink"] = sink;
    j["diveDepth"] = depth;
    j["diveLookUpPitch"] = lookUpPitch;
    j["diveTilt"] = tilt;
    j["diveSurfaceBlend"] = surfaceBlend;
    j["diveBubbles"] = bubbles;
  }
  /// @brief JSON から調整値を読み込む（"dive*" キー）
  /// @param j 読み込む JSON（無いキー・型が違うキーは現在の値のまま）
  void ReadJson(const nlohmann::json &j) {
    auto f = [&](const char *k, float &o) { if (j.contains(k) && j[k].is_number()) o = j[k].get<float>(); };
    auto b = [&](const char *k, bool &o) { if (j.contains(k) && j[k].is_boolean()) o = j[k].get<bool>(); };
    b("diveEnabled", enabled);
    f("diveAnticipation", anticipation);
    f("diveLift", lift);
    f("divePlunge", plunge);
    f("diveFovBoost", fovBoost);
    f("diveSink", sink);
    f("diveDepth", depth);
    f("diveLookUpPitch", lookUpPitch);
    f("diveTilt", tilt);
    f("diveSurfaceBlend", surfaceBlend);
    b("diveBubbles", bubbles);
  }
#if RC_ENABLE_IMGUI
  /// @brief 飛び込みの調整 UI を ImGui に描画する
  void DrawImGui() {
    ImGui::Checkbox("Dive Enabled", &enabled);
    ImGui::DragFloat("Dive Anticipation (s)", &anticipation, 0.01f, 0.0f, 2.0f);
    ImGui::DragFloat("Dive Lift (m)", &lift, 0.05f, 0.0f, 10.0f);
    ImGui::DragFloat("Dive Plunge (s)", &plunge, 0.01f, 0.1f, 5.0f);
    ImGui::DragFloat("Dive FOV Boost", &fovBoost, 0.01f, 1.0f, 2.0f);
    ImGui::DragFloat("Dive Sink (s)", &sink, 0.01f, 0.1f, 10.0f);
    ImGui::DragFloat("Dive Depth (m)", &depth, 0.5f, 1.0f, 200.0f);
    ImGui::DragFloat("Dive Look Up Pitch", &lookUpPitch, 0.01f, -1.5f, 1.5708f);
    ImGui::DragFloat("Dive Tilt (s)", &tilt, 0.01f, 0.0f, 5.0f);
    ImGui::DragFloat("Dive Surface Blend (s)", &surfaceBlend, 0.01f, 0.0f, 2.0f);
    ImGui::Checkbox("Dive Bubbles", &bubbles);
  }
#endif
};

/// @brief 真上視点のカメラを水へ飛び込ませ、深海色まで沈める
/// @details ため → 落下（画角が広がる）→ 着水（水中一式＋ラジアルブラー＋上へ昇る水滴＋泡）
///          → 見上げながら沈む → 深さが look.deepDepth に達したら IsDone()。
///          IsDone() のあいだも緩く沈み続けるので、呼び出し側はその間に遷移を要求する。
///
///          段階（ため / 落下 / 沈降 / 暗くなりきった）は以前は enum + switch だったが、
///          段階ごとの動きと「次へ進む条件」を 1 クラスずつに分けるため State パターンにした
///          （StateMachine.h）。次の段階は各状態クラス自身が決める。未開始は「状態が無い」で表す。
class DiveSequence final : public CameraSequence {
public:
  /// @brief 飛び込みを開始する（カメラの現在の位置・向き・画角を開始状態として覚える）
  /// @param cam     動かすカメラ（Transform と CameraComponent が必要）
  /// @param waterY  水面のワールド Y
  /// @param p       飛び込みの調整値（演出中は参照を保持するので寿命に注意）
  /// @param look    水中の見た目（演出中は参照を保持するので寿命に注意）
  /// @param bubbles 泡のエミッタ（nullptr なら泡なし）
  /// @return 開始できた（または既に動作中）なら true。カメラが不正なら false
  bool Begin(const std::shared_ptr<Chaso::Entity> &cam, float waterY, const DiveParams &p,
             const UnderwaterLook::Params &look, Bubbles *bubbles);

  /// @brief 飛び込みを終える（水中エフェクト・レンズ演出・泡を止めて状態をリセットする）
  /// @param restoreCamera カメラの位置・向き・画角を開始時へ戻すか（中断用）
  void End(bool restoreCamera) {
    Chaso::PostProcess *pp = Chaso::GetRenderContext().GetPostProcess();
    if (effectsOn_) UnderwaterLook::RemoveStack(pp);
    lens_.Clear(pp);
    if (bubbles_) bubbles_->SetEmission(0);
    if (restoreCamera) {
      if (auto cam = LockCamera()) {
        if (auto *tr = cam->GetComponent<Chaso::TransformComponent>()) {
          tr->position = basePos_;
          tr->rotation = baseRot_;
        }
        if (auto *cc = cam->GetComponent<Chaso::CameraComponent>()) cc->fovY = baseFov_;
      }
    }
    *this = DiveSequence{};
  }

  /// @brief 演出中か
  /// @return Begin 後、End されるまで true
  bool IsActive() const override { return fsm_.HasState(); }
  /// @brief 画面が深海色まで暗くなりきったか（呼び出し側はここで遷移を要求する）
  /// @return Done 段階なら true
  bool IsDone() const;
  /// @brief Done 段階に入ってからの経過時間
  /// @return 経過時間（秒）。Done 以外では 0
  float DoneTime() const;
  /// @brief カメラの水面からの深さ
  /// @return 深さ（m。水面より下が正）
  float Depth() const { return depth_; }

  /// @brief 今の段階の名前（ログ・デバッグ表示用）
  /// @return "none" / "anticipate" / "plunge" / "sink" / "done"
  const char *PhaseName() const override { return fsm_.HasState() ? fsm_.CurrentName() : "none"; }

private:
  class AnticipateState; ///< ため：少し持ち上がる
  class PlungeState;     ///< 落下：加速しながら水面へ
  class SinkState;       ///< 沈降：見上げながら沈む
  class DoneState;       ///< 暗くなりきった：遷移を待ちながら緩く沈む

  static constexpr float kDoneSinkSpeed = 4.0f; ///< Done 段階で沈み続ける速さ（m/秒）

  /// @brief Step の間だけ有効な、カメラのコンポーネント（状態クラスが書き換える）
  struct CameraParts {
    Chaso::TransformComponent *tr = nullptr; ///< カメラの Transform
    Chaso::CameraComponent *cc = nullptr;    ///< カメラの CameraComponent
  };

  /// @brief Update の対象か
  /// @return Begin 済みで調整値がそろっていれば true
  bool IsRunning() const override { return fsm_.HasState() && p_ && look_; }
  /// @brief 段階ごとにカメラを動かし、着水後は深さに応じて水中エフェクトを更新する
  /// @param dt 経過時間（秒）
  /// @return カメラが消えていたら false
  bool Step(float dt) override;

  /// @brief 着水の瞬間に水中エフェクト一式・レンズ演出・泡を開始する
  void OnSplash() {
    submerged_ = 0.0f;
    if (Chaso::PostProcess *pp = Chaso::GetRenderContext().GetPostProcess()) {
      UnderwaterLook::SetupLight(pp, *look_, waterY_);
      UnderwaterLook::AddStack(pp);
      UnderwaterLook::SetLerp(pp, 0.0f);
      UnderwaterLook::ApplyFogByDepth(pp, *look_, 0.0f);
      // 着水：泡が上へ昇る＋一瞬暗く沈む
      lens_.Trigger(pp, 1.0f, -1.3f, ExposureFlashDefaults::kDiveEv, ExposureFlashDefaults::kDiveDuration);
      effectsOn_ = true;
    }
    if (bubbles_ && p_->bubbles) bubbles_->SetEmission(Bubbles::kEmitPerFrame);
    Chaso::Log::Print("[WaterCameraFx] dive: splash");
  }

  const DiveParams *p_ = nullptr;                 ///< 調整値（Begin で渡されたもの）
  const UnderwaterLook::Params *look_ = nullptr;  ///< 水中の見た目（Begin で渡されたもの）
  Bubbles *bubbles_ = nullptr;                    ///< 泡のエミッタ（nullptr 可）
  StateMachine<DiveSequence> fsm_;                ///< 段階のステートマシン（状態が無い＝未開始）
  CameraParts cam_{};                             ///< Step の間だけ有効なカメラのコンポーネント
  Chaso::Vector3 basePos_{};                         ///< 開始時のカメラ位置
  Chaso::Vector3 baseRot_{};                         ///< 開始時のカメラ回転
  float baseFov_ = 0.45f;                         ///< 開始時の画角（rad）
  float waterY_ = 0.0f;                           ///< 水面のワールド Y
  float depth_ = 0.0f;                            ///< カメラの深さ（m）
  float submerged_ = 0.0f;                        ///< 着水してからの経過時間（秒）
  bool effectsOn_ = false;                        ///< 水中エフェクトを積んだか
  LensFx lens_;                                   ///< 着水時のレンズ演出
};

// ---- DiveSequence の状態クラス（遷移先を先に定義する：Done ← Sink ← Plunge ← Anticipate）----

/// @brief 暗くなりきった：遷移が始まるまで止まって見えないよう緩く沈み続ける
class DiveSequence::DoneState final : public IState<DiveSequence> {
public:
  void OnEnter(DiveSequence &owner, StateMachine<DiveSequence> &machine) override {
    (void)machine;
    owner.ResetPhaseTime();
  }
  void OnUpdate(DiveSequence &owner, StateMachine<DiveSequence> &machine, float deltaTime) override {
    (void)machine;
    owner.cam_.tr->position.y -= kDoneSinkSpeed * deltaTime; // 遷移が始まるまで止まって見えないように
  }
  const char *Name() const override { return "done"; }
};

/// @brief 沈降：減速しながら沈み、見上げる向きへ傾け、広げた画角を元へ戻す
class DiveSequence::SinkState final : public IState<DiveSequence> {
public:
  /// @brief 着水の瞬間：段階の時間を戻し、水中エフェクト一式を開始する
  void OnEnter(DiveSequence &owner, StateMachine<DiveSequence> &machine) override {
    (void)machine;
    owner.ResetPhaseTime();
    owner.OnSplash();
  }
  void OnUpdate(DiveSequence &owner, StateMachine<DiveSequence> &machine, float deltaTime) override {
    (void)deltaTime;
    const DiveParams &p = *owner.p_;
    Chaso::TransformComponent *tr = owner.cam_.tr;
    const float t = owner.PhaseTime();
    const float u = t / (std::max)(p.sink, 1e-3f);
    tr->position.y = owner.waterY_ - p.depth * Chaso::Ease::Evaluate(Chaso::EaseType::OutQuad, u);
    const float tilt = (p.tilt > 0.0f) ? Smooth01(t / p.tilt) : 1.0f;
    tr->rotation.x = owner.baseRot_.x + (p.lookUpPitch - owner.baseRot_.x) * tilt;
    owner.cam_.cc->fovY = owner.baseFov_ * (p.fovBoost - (p.fovBoost - 1.0f) * Chaso::Ease::Evaluate(Chaso::EaseType::OutQuad, u));
    // 画面が深海色になりきった時点で終わり（沈みきるまで待つと暗い時間が延びるだけ）
    if (u >= 1.0f || (owner.waterY_ - tr->position.y) >= owner.look_->deepDepth) {
      machine.ChangeState<DoneState>();
    }
  }
  const char *Name() const override { return "sink"; }
};

/// @brief 落下：加速しながら水面へ落ち、画角を広げて速度感を出す。水面に届いたら着水
class DiveSequence::PlungeState final : public IState<DiveSequence> {
public:
  void OnEnter(DiveSequence &owner, StateMachine<DiveSequence> &machine) override {
    (void)machine;
    owner.ResetPhaseTime();
  }
  void OnUpdate(DiveSequence &owner, StateMachine<DiveSequence> &machine, float deltaTime) override {
    (void)deltaTime;
    const DiveParams &p = *owner.p_;
    Chaso::TransformComponent *tr = owner.cam_.tr;
    const float u = owner.PhaseTime() / (std::max)(p.plunge, 1e-3f);
    const float e = Chaso::Ease::Evaluate(Chaso::EaseType::InQuad, u);
    const float startY = owner.basePos_.y + ((p.anticipation > 0.0f) ? p.lift : 0.0f);
    tr->position.y = startY + (owner.waterY_ - startY) * e;
    owner.cam_.cc->fovY = owner.baseFov_ * (1.0f + (p.fovBoost - 1.0f) * e);
    if (u >= 1.0f) {
      tr->position.y = owner.waterY_;
      machine.ChangeState<SinkState>(); // 着水の処理は SinkState::OnEnter
    }
  }
  const char *Name() const override { return "plunge"; }
};

/// @brief ため：少し持ち上がる
class DiveSequence::AnticipateState final : public IState<DiveSequence> {
public:
  void OnEnter(DiveSequence &owner, StateMachine<DiveSequence> &machine) override {
    (void)machine;
    owner.ResetPhaseTime();
  }
  void OnUpdate(DiveSequence &owner, StateMachine<DiveSequence> &machine, float deltaTime) override {
    (void)deltaTime;
    const DiveParams &p = *owner.p_;
    const float u = owner.PhaseTime() / (std::max)(p.anticipation, 1e-3f);
    owner.cam_.tr->position.y = owner.basePos_.y + p.lift * Chaso::Ease::Evaluate(Chaso::EaseType::OutCubic, u);
    if (u >= 1.0f) machine.ChangeState<PlungeState>();
  }
  const char *Name() const override { return "anticipate"; }
};

// ---- DiveSequence のうち、状態クラスを使う関数（状態クラスが完全型になってから定義する）----

inline bool DiveSequence::Begin(const std::shared_ptr<Chaso::Entity> &cam, float waterY, const DiveParams &p,
                                const UnderwaterLook::Params &look, Bubbles *bubbles) {
  if (fsm_.HasState()) return true;
  if (!cam) return false;
  auto *tr = cam->GetComponent<Chaso::TransformComponent>();
  auto *cc = cam->GetComponent<Chaso::CameraComponent>();
  if (!tr || !cc) return false;

  *this = DiveSequence{};
  p_ = &p;
  look_ = &look;
  bubbles_ = bubbles;
  BindCamera(cam);
  basePos_ = tr->position;
  baseRot_ = tr->rotation;
  baseFov_ = cc->fovY;
  waterY_ = waterY;
  depth_ = waterY - tr->position.y;
  // ためが 0 秒なら落下から始める
  if (p.anticipation > 0.0f) {
    fsm_.ChangeState<AnticipateState>();
  } else {
    fsm_.ChangeState<PlungeState>();
  }
  fsm_.ApplyPending(*this); // Begin の直後から IsActive() が true になるよう、すぐ切り替える
  return true;
}

inline bool DiveSequence::IsDone() const { return fsm_.IsIn<DoneState>(); }

inline float DiveSequence::DoneTime() const { return fsm_.IsIn<DoneState>() ? PhaseTime() : 0.0f; }

inline bool DiveSequence::Step(float dt) {
  auto cam = LockCamera();
  if (!cam) return false;
  auto *tr = cam->GetComponent<Chaso::TransformComponent>();
  auto *cc = cam->GetComponent<Chaso::CameraComponent>();
  if (!tr || !cc) return false;
  const DiveParams &p = *p_;

  // 段階ごとのカメラの動きは状態クラスへ任せる（遷移もそちらで決まる）
  AdvancePhaseTime(dt);
  cam_ = {tr, cc};
  fsm_.Update(*this, dt);
  cam_ = {};

  depth_ = waterY_ - tr->position.y;

  // 着水後：水中エフェクトを surfaceBlend 秒で掛けきり、深さに応じてフォグを暗くする
  if (effectsOn_) {
    submerged_ += dt;
    Chaso::PostProcess *pp = Chaso::GetRenderContext().GetPostProcess();
    const float blend = (p.surfaceBlend > 0.0f) ? Smooth01(submerged_ / p.surfaceBlend) : 1.0f;
    UnderwaterLook::SetLerp(pp, blend);
    UnderwaterLook::ApplyFogByDepth(pp, *look_, depth_);
    // 暗くなりきる前に水滴を消しきる（残ったまま次のシーンへ切り替わると一瞬で消えて見える）。
    // Done の直後に遷移が始まるので、深海色の 8 割まで沈んで画面がほぼ暗くなった時点で消し始める
    // （早すぎると、突入直後の気泡がまだ見えているうちに消えてしまう）。
    // タイマーを縮めると全粒が同時に消えるので、粒ごとに時間差で痩せさせる
    const bool nearDark = fsm_.IsIn<DoneState>() ||
                          (fsm_.IsIn<SinkState>() && depth_ >= look_->deepDepth * 0.8f);
    if (nearDark) lens_.DrainDroplets(pp, kDropletDrainTime);
    lens_.Update(pp, dt);
  }
  if (bubbles_) bubbles_->Follow(*tr, waterY_);
  return true;
}

// ------------------------------------------------------------------
// 浮上（深海 → 水面 → 真上視点へ上昇）
// ------------------------------------------------------------------

/// @brief 浮上の調整値（JSON キーは "rise*"）
struct RiseParams {
  bool enabled = true;        ///< 浮上演出を使うか
  float depth = 26.0f;        ///< 浮上を始める深さ（m）。UnderwaterLook の deepDepth より深く
  float underwaterTime = 2.4f;///< 水面の直下まで上がる時間（秒）
  float ease = 2.2f;          ///< 水中の速度カーブ（1 - (1-t)^ease。暗い深海は速く抜ける）
  float pitchStart = -0.35f;  ///< 浮上開始時に見上げる角度（rad）
  float climbTime = 2.0f;     ///< 水面を抜けてから最終位置（真上視点）までの時間（秒）
  float surfaceBlend = 0.5f;  ///< 水面を抜けてから水中エフェクトが消えきるまで（秒）
  bool bubbles = true;        ///< 水中で泡を出すか

  /// @brief 調整値を JSON へ書き込む（"rise*" キー）
  /// @param j 書き込み先の JSON（呼び出し側の Serialize 用オブジェクト）
  void WriteJson(nlohmann::json &j) const {
    j["riseEnabled"] = enabled;
    j["riseDepth"] = depth;
    j["riseUnderwaterTime"] = underwaterTime;
    j["riseEase"] = ease;
    j["risePitchStart"] = pitchStart;
    j["riseClimbTime"] = climbTime;
    j["riseSurfaceBlend"] = surfaceBlend;
    j["riseBubbles"] = bubbles;
  }
  /// @brief JSON から調整値を読み込む（"rise*" キー）
  /// @param j 読み込む JSON（無いキー・型が違うキーは現在の値のまま）
  void ReadJson(const nlohmann::json &j) {
    auto f = [&](const char *k, float &o) { if (j.contains(k) && j[k].is_number()) o = j[k].get<float>(); };
    auto b = [&](const char *k, bool &o) { if (j.contains(k) && j[k].is_boolean()) o = j[k].get<bool>(); };
    b("riseEnabled", enabled);
    f("riseDepth", depth);
    f("riseUnderwaterTime", underwaterTime);
    f("riseEase", ease);
    f("risePitchStart", pitchStart);
    f("riseClimbTime", climbTime);
    f("riseSurfaceBlend", surfaceBlend);
    b("riseBubbles", bubbles);
  }
#if RC_ENABLE_IMGUI
  /// @brief 浮上の調整 UI を ImGui に描画する
  void DrawImGui() {
    ImGui::Checkbox("Rise Enabled", &enabled);
    ImGui::DragFloat("Rise Depth (m)", &depth, 0.5f, 1.0f, 200.0f);
    ImGui::DragFloat("Rise Underwater (s)", &underwaterTime, 0.05f, 0.2f, 10.0f);
    ImGui::DragFloat("Rise Ease", &ease, 0.05f, 1.0f, 5.0f);
    ImGui::DragFloat("Rise Pitch Start", &pitchStart, 0.01f, -1.5f, 1.5f);
    ImGui::DragFloat("Rise Climb (s)", &climbTime, 0.05f, 0.2f, 10.0f);
    ImGui::DragFloat("Rise Surface Blend (s)", &surfaceBlend, 0.01f, 0.0f, 3.0f);
    ImGui::Checkbox("Rise Bubbles", &bubbles);
  }
#endif
};

/// @brief カメラを深海に置き、水面へ浮上させてから元の位置・向き（真上視点など）へ上昇させる
/// @details Begin の時点でカメラが置かれている位置・向きが「最終位置」になる。
///          1. 水中  : 深海から水面の直下まで。暗い深海は速く抜け、水面の手前で減速する。
///                     向きは見上げ → 水平へ。深さに応じてフォグが明るくなる。
///          2. 上昇  : 水面を抜け（ラジアルブラー＋下へ垂れる水滴）、水平線を見ながら上がり、
///                     最後に最終の向き（真上視点なら真下）へ傾く。
///          水中エフェクトは Begin で積み、水面を抜けたら surfaceBlend 秒で外す。
///
///          段階（水中 / 上昇 / 動きは終わり後始末中）は State パターン（StateMachine.h）で表し、
///          次の段階は各状態クラス自身が決める。後始末が済んだら状態を空にする（＝未開始と同じ）。
class RiseSequence final : public CameraSequence {
public:
  /// @brief 浮上を開始する（カメラを深海の開始位置へ移し、水中エフェクトを積む）
  /// @param cam     動かすカメラ（Transform が必要。現在の位置・向きが最終位置になる）
  /// @param waterY  水面のワールド Y
  /// @param p       浮上の調整値（演出中は参照を保持するので寿命に注意）
  /// @param look    水中の見た目（演出中は参照を保持するので寿命に注意）
  /// @param bubbles 泡のエミッタ（nullptr なら泡なし）
  /// @return 開始できたら true。カメラが不正なら false
  bool Begin(const std::shared_ptr<Chaso::Entity> &cam, float waterY, const RiseParams &p,
             const UnderwaterLook::Params &look, Bubbles *bubbles);

  /// @brief 途中で止める。カメラは最終位置へ置き、画面効果は外す
  void End() {
    if (auto cam = LockCamera()) {
      if (auto *tr = cam->GetComponent<Chaso::TransformComponent>()) {
        tr->position = goalPos_;
        tr->rotation = goalRot_;
      }
    }
    Chaso::PostProcess *pp = Chaso::GetRenderContext().GetPostProcess();
    if (effectsOn_) UnderwaterLook::RemoveStack(pp);
    lens_.Clear(pp);
    if (bubbles_) bubbles_->SetEmission(0);
    *this = RiseSequence{};
  }

  /// @brief カメラがまだ動いているか（入力を止める判定に使う）
  /// @return Underwater / Climb 段階なら true
  bool IsMoving() const;
  /// @brief 画面効果の後始末まで含めてまだ動いているか
  /// @return 状態があれば（Underwater / Climb / Done）true
  bool IsActive() const override { return fsm_.HasState(); }

  /// @brief 今の段階の名前（ログ・デバッグ表示用）
  /// @return "none" / "underwater" / "climb" / "done"
  const char *PhaseName() const override { return fsm_.HasState() ? fsm_.CurrentName() : "none"; }

private:
  class UnderwaterState; ///< 水中：深海から水面直下へ
  class ClimbState;      ///< 上昇：水面を抜けて最終位置へ
  class DoneState;       ///< カメラは止まり、画面効果の後始末中

  static constexpr float kUnderSurface = 0.6f; ///< 水中フェーズの終点（水面の少し下）

  /// @brief Update の対象か
  /// @return Begin 済みで調整値がそろっていれば true
  bool IsRunning() const override { return fsm_.HasState() && p_ && look_; }
  /// @brief 段階ごとにカメラを動かし、水面通過・水中エフェクトの解除・後始末を進める
  /// @param dt 経過時間（秒）
  /// @return カメラが消えていたら false（そのときは End 済み）
  bool Step(float dt) override;

  /// @brief カメラが止まり画面効果もすべて消えたので、泡を止めて状態を空にする（未開始と同じになる）
  /// @details 「状態が無い」は状態クラスでは表せないので、本体が Step の最後（状態の更新の外）で行う。
  void Finish() {
    if (bubbles_) bubbles_->SetEmission(0);
    fsm_ = StateMachine<RiseSequence>{};
  }

  const RiseParams *p_ = nullptr;                    ///< 調整値（Begin で渡されたもの）
  const UnderwaterLook::Params *look_ = nullptr;     ///< 水中の見た目（Begin で渡されたもの）
  Bubbles *bubbles_ = nullptr;                       ///< 泡のエミッタ（nullptr 可）
  StateMachine<RiseSequence> fsm_;                   ///< 段階のステートマシン（状態が無い＝未開始 / 終了）
  Chaso::TransformComponent *camTr_ = nullptr;              ///< Step の間だけ有効なカメラの Transform（状態クラスが書き換える）
  float waterY_ = 0.0f;                              ///< 水面のワールド Y
  Chaso::Vector3 startPos_{}, surfacePos_{}, goalPos_{}; ///< 開始位置 / 水面直下の中継点 / 最終位置
  Chaso::Vector3 startRot_{}, goalRot_{};               ///< 開始時の向き / 最終の向き
  bool effectsOn_ = false;                           ///< 水中エフェクトを積んでいるか
  bool surfaced_ = false;                            ///< 水面を抜けたか
  float surfacedTime_ = 0.0f;                        ///< 水面を抜けてからの経過時間（秒）
  bool emitting_ = false;                            ///< 泡を出しているか
  LensFx lens_;                                      ///< 出水時のレンズ演出
};

// ---- RiseSequence の状態クラス（遷移先を先に定義する：Done ← Climb ← Underwater）----

/// @brief カメラは最終位置で止まっている。画面効果が消えきるのを待つ（後始末は RiseSequence::Step）
class RiseSequence::DoneState final : public IState<RiseSequence> {
public:
  void OnEnter(RiseSequence &owner, StateMachine<RiseSequence> &machine) override {
    (void)machine;
    owner.ResetPhaseTime();
    Chaso::Log::Print("[WaterCameraFx] rise finished");
  }
  void OnUpdate(RiseSequence &owner, StateMachine<RiseSequence> &machine, float deltaTime) override {
    (void)owner;
    (void)machine;
    (void)deltaTime;
  }
  const char *Name() const override { return "done"; }
};

/// @brief 上昇：水面直下から最終位置へ。水面を抜けた直後は水平線を見せ、上がりきる手前で最終の向きへ傾く
class RiseSequence::ClimbState final : public IState<RiseSequence> {
public:
  void OnEnter(RiseSequence &owner, StateMachine<RiseSequence> &machine) override {
    (void)machine;
    owner.ResetPhaseTime();
  }
  void OnUpdate(RiseSequence &owner, StateMachine<RiseSequence> &machine, float deltaTime) override {
    (void)deltaTime;
    const RiseParams &p = *owner.p_;
    Chaso::TransformComponent *tr = owner.camTr_;
    const float u = owner.PhaseTime() / (std::max)(p.climbTime, 1e-3f);
    tr->position = Chaso::Lerp(owner.surfacePos_, owner.goalPos_, Smooth01(u));
    // 水面を抜けた直後は水平線を見せ、上がりきる手前で最終の向きへ傾く
    const float r = Smooth01((u - 0.2f) / 0.8f);
    tr->rotation = Chaso::Lerp({0.0f, owner.goalRot_.y, owner.goalRot_.z}, owner.goalRot_, r);
    if (u >= 1.0f) {
      tr->position = owner.goalPos_;
      tr->rotation = owner.goalRot_;
      machine.ChangeState<DoneState>();
    }
  }
  const char *Name() const override { return "climb"; }
};

/// @brief 水中：深海から水面直下へ（序盤ほど速い）。向きは見上げ → 水平へ
class RiseSequence::UnderwaterState final : public IState<RiseSequence> {
public:
  void OnEnter(RiseSequence &owner, StateMachine<RiseSequence> &machine) override {
    (void)machine;
    owner.ResetPhaseTime();
  }
  void OnUpdate(RiseSequence &owner, StateMachine<RiseSequence> &machine, float deltaTime) override {
    (void)deltaTime;
    const RiseParams &p = *owner.p_;
    Chaso::TransformComponent *tr = owner.camTr_;
    const float u = owner.PhaseTime() / (std::max)(p.underwaterTime, 1e-3f);
    const float e = EaseOutPow(u, p.ease);
    tr->position = Chaso::Lerp(owner.startPos_, owner.surfacePos_, e);
    tr->rotation = Chaso::Lerp(owner.startRot_, {0.0f, owner.goalRot_.y, owner.goalRot_.z}, Smooth01(u));
    if (u >= 1.0f) machine.ChangeState<ClimbState>();
  }
  const char *Name() const override { return "underwater"; }
};

// ---- RiseSequence のうち、状態クラスを使う関数（状態クラスが完全型になってから定義する）----

inline bool RiseSequence::Begin(const std::shared_ptr<Chaso::Entity> &cam, float waterY, const RiseParams &p,
                                const UnderwaterLook::Params &look, Bubbles *bubbles) {
  if (!cam) return false;
  auto *tr = cam->GetComponent<Chaso::TransformComponent>();
  if (!tr) return false;

  // 現在のカメラを最終位置として覚え、深海の開始位置・水面直下の中継点を決める
  *this = RiseSequence{};
  p_ = &p;
  look_ = &look;
  bubbles_ = bubbles;
  BindCamera(cam);
  waterY_ = waterY;
  goalPos_ = tr->position;
  goalRot_ = tr->rotation;
  startPos_ = {goalPos_.x, waterY - p.depth, goalPos_.z};
  startRot_ = {p.pitchStart, goalRot_.y, goalRot_.z};
  surfacePos_ = {goalPos_.x, waterY - kUnderSurface, goalPos_.z};
  tr->position = startPos_;
  tr->rotation = startRot_;

  // 最初から完全に水中の見た目で始める。泡は水面に届かない深さから始まるときだけ出す
  if (Chaso::PostProcess *pp = Chaso::GetRenderContext().GetPostProcess()) {
    UnderwaterLook::SetupLight(pp, look, waterY);
    UnderwaterLook::AddStack(pp);
    UnderwaterLook::SetLerp(pp, 1.0f);
    UnderwaterLook::ApplyFogByDepth(pp, look, p.depth);
    effectsOn_ = true;
  }
  if (bubbles_ && p.bubbles && p.depth > Bubbles::kMinDepth + 1.0f) {
    bubbles_->SetEmission(Bubbles::kEmitPerFrame);
    emitting_ = true;
  }
  fsm_.ChangeState<UnderwaterState>();
  fsm_.ApplyPending(*this); // Begin の直後から IsActive() / IsMoving() が true になるよう、すぐ切り替える
  Chaso::Log::Print("[WaterCameraFx] rise begin");
  return true;
}

inline bool RiseSequence::IsMoving() const {
  return fsm_.IsIn<UnderwaterState>() || fsm_.IsIn<ClimbState>();
}

inline bool RiseSequence::Step(float dt) {
  Chaso::PostProcess *pp = Chaso::GetRenderContext().GetPostProcess();
  auto cam = LockCamera();
  auto *tr = cam ? cam->GetComponent<Chaso::TransformComponent>() : nullptr;
  if (!tr) {
    End();
    return false;
  }
  const RiseParams &p = *p_;

  // 段階ごとのカメラの動きは状態クラスへ任せる（遷移もそちらで決まる）
  AdvancePhaseTime(dt);
  camTr_ = tr;
  fsm_.Update(*this, dt);
  camTr_ = nullptr;

  const float depth = waterY_ - tr->position.y;

  // 泡は水面に届かない深さまでで止める
  if (emitting_ && depth < Bubbles::kMinDepth + 1.0f) {
    bubbles_->SetEmission(0);
    emitting_ = false;
  }
  if (bubbles_) bubbles_->Follow(*tr, waterY_);

  // 水面を抜けた瞬間：出水の演出を出し、水中エフェクトを外し始める
  if (effectsOn_ && !surfaced_ && depth <= 0.0f) {
    surfaced_ = true;
    surfacedTime_ = 0.0f;
    // 出水：水滴が下へ垂れる＋一瞬白く飛ぶ
    lens_.Trigger(pp, 0.7f, 1.3f, ExposureFlashDefaults::kEmergeEv, ExposureFlashDefaults::kEmergeDuration);
  }
  // 水中では深さに応じてフォグを明るくし、水面を抜けた後は surfaceBlend 秒で水中エフェクトを外す
  if (effectsOn_) {
    if (!surfaced_) {
      UnderwaterLook::ApplyFogByDepth(pp, *look_, depth);
    } else {
      surfacedTime_ += dt;
      const float blend = (p.surfaceBlend > 0.0f) ? 1.0f - Smooth01(surfacedTime_ / p.surfaceBlend) : 0.0f;
      UnderwaterLook::SetLerp(pp, blend);
      if (blend <= 0.0f) {
        UnderwaterLook::RemoveStack(pp);
        effectsOn_ = false;
      }
    }
  }
  lens_.Update(pp, dt);

  // カメラが止まり、画面効果もすべて消えたら完全に終了
  if (fsm_.IsIn<DoneState>() && !effectsOn_ && !lens_.Active()) Finish();
  return true;
}

// ------------------------------------------------------------------
// 空からの降下（Ascend 遷移で入ってきたとき：白 → 空 → 真上視点へ降りる）
// ------------------------------------------------------------------

/// @brief 降下の調整値（JSON キーは "descend*"）
struct DescendParams {
  bool enabled = true;       ///< 降下演出を使うか
  float height = 24.0f;      ///< 最終位置からどれだけ上から降りてくるか（m）
  float pitchStart = 0.08f;  ///< 降下開始時の向き（rad。0 で水平線、正で見下ろし）
  float duration = 2.2f;     ///< 最終位置まで降りる時間（秒）
  float flashEv = 2.5f;      ///< 白く飛んだ状態の露出（EV）。これが duration の前半で 0 へ戻る
  float flashDuration = 1.1f;///< 露出が戻りきるまで（秒）

  /// @brief 調整値を JSON へ書き込む（"descend*" キー）
  /// @param j 書き込み先の JSON（呼び出し側の Serialize 用オブジェクト）
  void WriteJson(nlohmann::json &j) const {
    j["descendEnabled"] = enabled;
    j["descendHeight"] = height;
    j["descendPitchStart"] = pitchStart;
    j["descendDuration"] = duration;
    j["descendFlashEv"] = flashEv;
    j["descendFlashDuration"] = flashDuration;
  }
  /// @brief JSON から調整値を読み込む（"descend*" キー）
  /// @param j 読み込む JSON（無いキー・型が違うキーは現在の値のまま）
  void ReadJson(const nlohmann::json &j) {
    auto f = [&](const char *k, float &o) { if (j.contains(k) && j[k].is_number()) o = j[k].get<float>(); };
    if (j.contains("descendEnabled") && j["descendEnabled"].is_boolean()) enabled = j["descendEnabled"].get<bool>();
    f("descendHeight", height);
    f("descendPitchStart", pitchStart);
    f("descendDuration", duration);
    f("descendFlashEv", flashEv);
    f("descendFlashDuration", flashDuration);
  }
};

/// @brief カメラを最終位置の上空へ置き、水平線を見た状態から最終位置・向きへ降ろす
/// @details Begin の時点でカメラが置かれている位置・向きが「最終位置」になる（RiseSequence と同じ）。
///          画面は白く飛んだ露出（flashEv）から始まり、降りながら元の明るさへ戻る。
///          ステージクリアの「空へ抜ける」（ClearAscendScript → Ascend 遷移）の受け側。
///          段階は「降下中か」の 1 つしかない（あとは露出の減衰だけ）ので、State パターンにはせず bool で持つ。
class DescendSequence final : public CameraSequence {
public:
  /// @brief 降下を開始する（カメラを上空の開始位置へ移し、白く飛んだ露出から始める）
  /// @param cam 動かすカメラ（Transform が必要。現在の位置・向きが最終位置になる）
  /// @param p   降下の調整値（演出中は参照を保持するので寿命に注意）
  /// @return 開始できたら true。カメラが不正なら false
  bool Begin(const std::shared_ptr<Chaso::Entity> &cam, const DescendParams &p) {
    if (!cam) return false;
    auto *tr = cam->GetComponent<Chaso::TransformComponent>();
    if (!tr) return false;
    *this = DescendSequence{};
    p_ = &p;
    BindCamera(cam);
    goalPos_ = tr->position;
    goalRot_ = tr->rotation;
    startPos_ = {goalPos_.x, goalPos_.y + p.height, goalPos_.z};
    startRot_ = {p.pitchStart, goalRot_.y, goalRot_.z};
    tr->position = startPos_;
    tr->rotation = startRot_;
    flash_.TriggerFromPeak(Chaso::GetRenderContext().GetPostProcess(), p.flashEv, p.flashDuration);
    moving_ = true;
    Chaso::Log::Print("[WaterCameraFx] descend begin");
    return true;
  }

  /// @brief 途中で止める。カメラは最終位置へ置き、露出は戻す
  void End() {
    if (auto cam = LockCamera()) {
      if (auto *tr = cam->GetComponent<Chaso::TransformComponent>()) {
        tr->position = goalPos_;
        tr->rotation = goalRot_;
      }
    }
    flash_.Clear(Chaso::GetRenderContext().GetPostProcess());
    *this = DescendSequence{};
  }

  /// @brief カメラがまだ動いているか（入力・UI を止める判定に使う）
  /// @return 降下中なら true
  bool IsMoving() const { return moving_; }
  /// @brief 露出の後始末まで含めてまだ動いているか
  /// @return 降下中または露出フラッシュ中なら true
  bool IsActive() const override { return moving_ || flash_.Active(); }

  /// @brief 今の段階の名前（ログ・デバッグ表示用）
  /// @return 降下中なら "descend"、露出の戻し中なら "fx"、それ以外は "none"
  const char *PhaseName() const override { return moving_ ? "descend" : (flash_.Active() ? "fx" : "none"); }

private:
  /// @brief Update の対象か
  /// @return Begin 済みなら true
  bool IsRunning() const override { return p_ != nullptr; }

  /// @brief カメラを最終位置へ降ろし、露出を戻していく
  /// @param dt 経過時間（秒）
  /// @return カメラが消えていたら false（そのときは End 済み）
  /// @note カメラが止まった後も露出の減衰は続ける。
  bool Step(float dt) override {
    Chaso::PostProcess *pp = Chaso::GetRenderContext().GetPostProcess();
    flash_.Update(pp, dt);
    if (!moving_) return true;
    auto cam = LockCamera();
    auto *tr = cam ? cam->GetComponent<Chaso::TransformComponent>() : nullptr;
    if (!tr) {
      End();
      return false;
    }
    AdvancePhaseTime(dt);
    const float u = PhaseTime() / (std::max)(p_->duration, 1e-3f);
    // 位置は最初に速く、最後にふわりと止まる。向きは少し遅れて真下（最終の向き）へ傾く
    tr->position = Chaso::Lerp(startPos_, goalPos_, Chaso::Ease::Evaluate(Chaso::EaseType::OutCubic, u));
    tr->rotation = Chaso::Lerp(startRot_, goalRot_, Smooth01((u - 0.15f) / 0.85f));
    if (u >= 1.0f) {
      tr->position = goalPos_;
      tr->rotation = goalRot_;
      moving_ = false;
      Chaso::Log::Print("[WaterCameraFx] descend finished");
    }
    return true;
  }

  const DescendParams *p_ = nullptr;   ///< 調整値（Begin で渡されたもの）
  bool moving_ = false;                ///< 降下中か
  Chaso::Vector3 startPos_{}, goalPos_{}; ///< 開始位置 / 最終位置
  Chaso::Vector3 startRot_{}, goalRot_{}; ///< 開始時の向き / 最終の向き
  ExposureFlash flash_;                ///< 白く飛んだ露出からの戻し
};

// ------------------------------------------------------------------
// 空へ抜ける（ステージクリア：その場から空へ跳ね上がり、白く飛ぶ）
// ------------------------------------------------------------------

/// @brief 跳ね上がりの調整値（JSON キーは ClearAscendScript 側で持つ）
struct AscendParams {
  float anticipation = 0.25f; ///< 沈み込む「ため」（秒）
  float dip = 0.6f;           ///< ための沈み込み（m）
  float launch = 1.3f;        ///< 跳ね上がる時間（秒）
  float height = 30.0f;       ///< 跳ね上がる高さ（m。水中から始まったときは水面までの深さを足す）
  float lookUpPitch = -0.8f;  ///< 跳ね上がりながら向く角度（rad。負で見上げ）
  float fovBoost = 1.25f;     ///< 跳ね上がり中の画角の広がり（倍率）
  float whiteStart = 0.45f;   ///< launch のこの割合から白へ飛ばし始める（0〜1）
  float whiteEv = 3.0f;       ///< 白く飛ばすときの露出の上限（EV）
};

/// @brief その場から空へ跳ね上がり、露出と白い幕で画面を白く飛ばす
/// @details ため → 跳ね上がり（加速しながら上へ、見上げながら、画角が広がる）。
///          跳ね上がりの後半で露出を上げ、白い幕（WhiteAlpha）を重ねていき、
///          幕が 1 に届いたら IsDone()。呼び出し側はそこで Ascend 遷移を要求する
///          （SceneManager は同じ白へ抜けるので継ぎ目が見えない）。
///          白い幕はポストプロセスの後に描く必要があるので、呼び出し側の OnOverlayRender で描く。
///
///          段階（ため / 跳ね上がり / 白くなりきった）は DiveSequence と同じく State パターン（StateMachine.h）で表す。
class AscendSequence final : public CameraSequence {
public:
  /// @brief 跳ね上がりを開始する（カメラの現在の位置・向き・画角を開始状態として覚える）
  /// @param cam    動かすカメラ（Transform と CameraComponent が必要）
  /// @param waterY 水面のワールド Y（水中から始まったときに上昇量へ深さを足すのに使う）
  /// @param p      跳ね上がりの調整値（演出中は参照を保持するので寿命に注意）
  /// @return 開始できたら true。カメラが不正なら false
  bool Begin(const std::shared_ptr<Chaso::Entity> &cam, float waterY, const AscendParams &p);

  /// @brief 途中で止める（露出を戻し、自分で積んだ ColorGrade を外す）
  /// @param restoreCamera カメラの位置・向き・画角を開始時へ戻すか
  void End(bool restoreCamera) {
    flash_.Clear(Chaso::GetRenderContext().GetPostProcess());
    if (restoreCamera) {
      if (auto cam = LockCamera()) {
        if (auto *tr = cam->GetComponent<Chaso::TransformComponent>()) {
          tr->position = basePos_;
          tr->rotation = baseRot_;
        }
        if (auto *cc = cam->GetComponent<Chaso::CameraComponent>()) cc->fovY = baseFov_;
      }
    }
    *this = AscendSequence{};
  }

  /// @brief 演出中か
  /// @return Begin 後、End されるまで true
  bool IsActive() const override { return fsm_.HasState(); }
  /// @brief 白い幕が 1 に届いたか（呼び出し側はここで Ascend 遷移を要求する）
  /// @return Done 段階なら true
  bool IsDone() const;
  /// @brief Done 段階に入ってからの経過時間
  /// @return 経過時間（秒）。Done 以外では 0
  float DoneTime() const;
  /// @brief 白い幕の不透明度。呼び出し側が OnOverlayRender で画面全体に敷く
  /// @return 不透明度（0〜1）
  float WhiteAlpha() const { return white_; }

  /// @brief 今の段階の名前（ログ・デバッグ表示用）
  /// @return "none" / "anticipate" / "launch" / "done"
  const char *PhaseName() const override { return fsm_.HasState() ? fsm_.CurrentName() : "none"; }

private:
  class AnticipateState; ///< ため：少し沈み込む
  class LaunchState;     ///< 跳ね上がり：空へ抜けながら白へ飛ばす
  class DoneState;       ///< 白くなりきった：遷移を待ちながら上がり続ける

  /// @brief Step の間だけ有効な、カメラのコンポーネントと PostProcess（状態クラスが書き換える）
  struct FrameParts {
    Chaso::TransformComponent *tr = nullptr; ///< カメラの Transform
    Chaso::CameraComponent *cc = nullptr;    ///< カメラの CameraComponent
    Chaso::PostProcess *pp = nullptr;        ///< 露出を上げる PostProcess（nullptr 可）
  };

  /// @brief Update の対象か
  /// @return Begin 済みで調整値があれば true
  bool IsRunning() const override { return fsm_.HasState() && p_; }
  /// @brief 段階ごとにカメラを動かし、後半で露出と白い幕を上げていく
  /// @param dt 経過時間（秒）
  /// @return カメラが消えていたら false
  bool Step(float dt) override;

  const AscendParams *p_ = nullptr;  ///< 調整値（Begin で渡されたもの）
  StateMachine<AscendSequence> fsm_; ///< 段階のステートマシン（状態が無い＝未開始）
  FrameParts frame_{};               ///< Step の間だけ有効なカメラのコンポーネントと PostProcess
  Chaso::Vector3 basePos_{};            ///< 開始時のカメラ位置
  Chaso::Vector3 baseRot_{};            ///< 開始時のカメラ回転
  float baseFov_ = 0.45f;            ///< 開始時の画角（rad）
  float rise_ = 0.0f;                ///< 跳ね上がる高さ（m。水中開始なら水面までの深さを含む）
  float white_ = 0.0f;               ///< 白い幕の不透明度（0〜1）
  ExposureFlash flash_;              ///< 白へ飛ばす露出
};

// ---- AscendSequence の状態クラス（遷移先を先に定義する：Done ← Launch ← Anticipate）----

/// @brief 白くなりきった：遷移が始まるまで止まって見えないよう上がり続ける
class AscendSequence::DoneState final : public IState<AscendSequence> {
public:
  void OnEnter(AscendSequence &owner, StateMachine<AscendSequence> &machine) override {
    (void)machine;
    owner.ResetPhaseTime();
    owner.white_ = 1.0f;
  }
  void OnUpdate(AscendSequence &owner, StateMachine<AscendSequence> &machine, float deltaTime) override {
    (void)machine;
    owner.frame_.tr->position.y += 6.0f * deltaTime; // 遷移が始まるまで止まって見えないように
  }
  const char *Name() const override { return "done"; }
};

/// @brief 跳ね上がり：最初は速く飛び出して空へ抜け、後半で露出と白い幕を上げる
class AscendSequence::LaunchState final : public IState<AscendSequence> {
public:
  void OnEnter(AscendSequence &owner, StateMachine<AscendSequence> &machine) override {
    (void)machine;
    owner.ResetPhaseTime();
  }
  void OnUpdate(AscendSequence &owner, StateMachine<AscendSequence> &machine, float deltaTime) override {
    (void)deltaTime;
    const AscendParams &p = *owner.p_;
    Chaso::TransformComponent *tr = owner.frame_.tr;
    const float u = (std::min)(owner.PhaseTime() / (std::max)(p.launch, 1e-3f), 1.0f);
    const float startY = owner.basePos_.y - ((p.anticipation > 0.0f) ? p.dip : 0.0f);
    // 最初は速く飛び出し（EaseOutQuad）、そのまま空へ抜けていく
    tr->position.y = startY + (owner.rise_ + p.dip) * Chaso::Ease::Evaluate(Chaso::EaseType::OutQuad, u);
    tr->rotation.x = owner.baseRot_.x + (p.lookUpPitch - owner.baseRot_.x) * Smooth01(u / 0.8f);
    const float fovK = std::sin(3.14159265f * (std::min)(u * 1.2f, 1.0f)); // 途中で広がって戻る
    owner.frame_.cc->fovY = owner.baseFov_ * (1.0f + (p.fovBoost - 1.0f) * fovK);
    // 後半で白へ：露出を上げ、白い幕を重ねる
    const float w = Smooth01((u - p.whiteStart) / (std::max)(1.0f - p.whiteStart, 1e-3f));
    owner.white_ = w;
    owner.flash_.Hold(owner.frame_.pp, p.whiteEv * w);
    if (u >= 1.0f) machine.ChangeState<DoneState>(); // 白い幕は DoneState::OnEnter で 1 に揃える
  }
  const char *Name() const override { return "launch"; }
};

/// @brief ため：少し沈み込む
class AscendSequence::AnticipateState final : public IState<AscendSequence> {
public:
  void OnEnter(AscendSequence &owner, StateMachine<AscendSequence> &machine) override {
    (void)machine;
    owner.ResetPhaseTime();
  }
  void OnUpdate(AscendSequence &owner, StateMachine<AscendSequence> &machine, float deltaTime) override {
    (void)deltaTime;
    const AscendParams &p = *owner.p_;
    const float u = owner.PhaseTime() / (std::max)(p.anticipation, 1e-3f);
    owner.frame_.tr->position.y = owner.basePos_.y - p.dip * Chaso::Ease::Evaluate(Chaso::EaseType::OutCubic, u);
    if (u >= 1.0f) machine.ChangeState<LaunchState>();
  }
  const char *Name() const override { return "anticipate"; }
};

// ---- AscendSequence のうち、状態クラスを使う関数（状態クラスが完全型になってから定義する）----

inline bool AscendSequence::Begin(const std::shared_ptr<Chaso::Entity> &cam, float waterY, const AscendParams &p) {
  if (!cam) return false;
  auto *tr = cam->GetComponent<Chaso::TransformComponent>();
  auto *cc = cam->GetComponent<Chaso::CameraComponent>();
  if (!tr || !cc) return false;
  *this = AscendSequence{};
  p_ = &p;
  BindCamera(cam);
  basePos_ = tr->position;
  baseRot_ = tr->rotation;
  baseFov_ = cc->fovY;
  // 水中で終わったステージ（沈み洞など）でも、水面を抜けて空まで上がるように深さを足す
  const float below = (std::max)(0.0f, waterY - basePos_.y);
  rise_ = p.height + below;
  // ためが 0 秒なら跳ね上がりから始める
  if (p.anticipation > 0.0f) {
    fsm_.ChangeState<AnticipateState>();
  } else {
    fsm_.ChangeState<LaunchState>();
  }
  fsm_.ApplyPending(*this); // Begin の直後から IsActive() が true になるよう、すぐ切り替える
  Chaso::Log::Print("[WaterCameraFx] ascend begin");
  return true;
}

inline bool AscendSequence::IsDone() const { return fsm_.IsIn<DoneState>(); }

inline float AscendSequence::DoneTime() const { return fsm_.IsIn<DoneState>() ? PhaseTime() : 0.0f; }

inline bool AscendSequence::Step(float dt) {
  auto cam = LockCamera();
  if (!cam) return false;
  auto *tr = cam->GetComponent<Chaso::TransformComponent>();
  auto *cc = cam->GetComponent<Chaso::CameraComponent>();
  if (!tr || !cc) return false;

  // 段階ごとのカメラの動きは状態クラスへ任せる（遷移もそちらで決まる）
  AdvancePhaseTime(dt);
  frame_ = {tr, cc, Chaso::GetRenderContext().GetPostProcess()};
  fsm_.Update(*this, dt);
  frame_ = {};
  return true;
}

} // namespace WaterCameraFx
