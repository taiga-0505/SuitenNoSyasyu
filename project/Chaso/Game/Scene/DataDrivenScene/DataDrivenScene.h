#pragma once
#include "Scene.h"
#include "SceneFlow.h"
#include "Common/EngineConfig.h"
#include "Common/FrameProfiler.h"
#include "Common/GameTime.h"
#include "Common/Math/MathUtils.h"
#include "Common/Math/Math.h"
#include "Camera/CameraController.h" // ctx.camera->GetWorldPos()（Scene.h は前方宣言のみ）
#include "RenderCommon.h"
#include "Render/Systems/RenderInteractiveWater.h"
#include <string>
#include <fstream>
#include <filesystem>
#include <nlohmann/json.hpp>
#include "Common/Log/Log.h"
#include "Input/Input.h"
#include "ECS/LevelLoader.h"

// 全コンポーネントのヘッダ（ファクトリ登録のため）
#include "ECS/TransformComponent.h"
#include "ECS/ModelRendererComponent.h"
#include "ECS/SpriteRendererComponent.h"
#include "ECS/TextRendererComponent.h"
#include "ECS/CameraComponent.h"
#include "ECS/LightComponent.h"
#include "ECS/ColliderComponent.h"
#include "ECS/AnimationComponent.h"
#include "ECS/BoneAttachmentComponent.h"
#include "ECS/PrimitiveMeshComponent.h"
#include "ECS/TextMeshComponent.h"
#include "ECS/SkyboxComponent.h"
#include "Skybox/ProceduralSky.h"
#include "ECS/SkydomeComponent.h"
#include "ECS/WaterComponent.h"
#include "ECS/RigidbodyComponent.h"
#include "ECS/NativeScriptComponent.h"
#include "ECS/AudioSourceComponent.h"
#include "ECS/AudioListenerComponent.h"
// ライトハンドルから取得した実体を操作するためのライトソース
#include "Graphics/Light/Directional/DirectionalLightSource.h"
#include "Graphics/Light/Point/PointLightSource.h"
#include "Graphics/Light/Spot/SpotLightSource.h"
#include "Graphics/Light/Area/AreaLightSource.h"
#include "ECS/GPUParticleComponent.h"

namespace Chaso {
/// @class DataDrivenScene
/// @brief JSON ファイルからエンティティを構築して動かす汎用シーンクラス
/// @details エディタからの作成・保存・読み込み・削除に対応する。
class DataDrivenScene : public Scene {
public:
  /// @brief コンストラクタ
  /// @param name シーン名（表示名 / 遷移キー）
  /// @param filePath シーン JSON ファイルのパス
  DataDrivenScene(const std::string& name, const std::string& filePath)
    : sceneName_(name), filePath_(filePath) {
    // コンポーネントファクトリの登録はプロセス全体で一度だけ行う
    static bool factoryInitialized = false;
    if (!factoryInitialized) {
      RegisterAllComponents();
      factoryInitialized = true;
    }
  }

  /// @brief シーン名を返す
  /// @return シーン名
  const char* Name() const override { return sceneName_.c_str(); }

  /// @brief 静的コライダーエンティティ（マップの壁・穴など。レンダラーやライトを持たない）か判定
  /// @param e 判定対象のエンティティ
  /// @return "is_wall" か "is_hole" タグを持っていれば true
  static bool IsStaticMapCollider(const Entity& e) {
      return e.HasTag("is_wall") || e.HasTag("is_hole");
  }

  /// @brief シーン入場時に JSON からエンティティを読み込み、ランタイム資源を初期化する
  /// @param ctx シーンコンテキスト
  void OnEnter(SceneContext& ctx) override {
    Load();
    resultTriggered_ = false;
    resultChangeRequested_ = false;
    resultDelayTimer_ = 0.0f;
    waterTime_ = 0.0f;

    // GameMode / GameState をリトライ前提の初期状態へ戻す。
    // Load() が GameMode を作り直すため通常はこれで二重に初期化される形になるが、
    // JSON の読み込みに失敗した場合や、派生シーンが独自の GameMode を差し替えている
    // 場合にも、スコアと経過時間が前回のプレイのまま残らないことを保証する。
    if (gameMode_) {
        gameMode_->ResetForRestart();
        // 「1 プレイの開始」などシーン入場時のゲーム固有処理は GameMode 側に任せる
        gameMode_->OnSceneEnter(*this, ctx);
    }

    // 読み込んだ全コンポーネントのランタイムハンドルを生成する
    for (auto& e : entities_) {
        InitializeRuntimeResources(*e, ctx);
    }

    // スクリプトの生成（OnCreate）もシーンの読み込み中に済ませる。
    // 以前は最初の Update（＝フェードインの最初のフレーム）で全スクリプトの OnCreate が走り、
    // 文字アトラスの作成・カットシーン用モデルのロード・GPU パーティクルの初期化・宝箱の部位生成などが
    // 1 フレームに集中して、ムービーの頭でカクついていた（60ms 超）。
    // ここで呼べば SceneManager::ChangeImmediately の WaitAllLoads の内側に入る。
    // 生成対象は UpdateEntities と同じく有効なエンティティだけ（無効な物は有効になった時に生成される）。
    // OnCreate で作られたエンティティ（InitDynamicEntityRuntime を呼ぶ）のために、コンテキストも先に渡しておく。
    currentContext_ = &ctx;
    {
        const size_t count = entities_.size(); // OnCreate で増えた分は pendingEntities_ に入る
        for (size_t i = 0; i < count; ++i) {
            auto& e = entities_[i];
            if (!e || !e->IsActive() || e->IsPendingDestroy()) continue;
            if (auto* nsc = e->GetComponent<NativeScriptComponent>()) {
                nsc->SetScene(this);
                nsc->SetSceneContext(&ctx);
                nsc->InstantiatePending();
            }
        }
        FlushPendingEntities();
    }

    // 新シーンのクリップをロードし終えた後に、どのシーンからも参照されなくなった
    // 音声クリップを解放する。前のシーンと共有している BGM は参照が残るので消えない。
    AudioEngine::Get().PurgeUnusedClips();

    // シーンに入った時点でメインカメラを反映しておく。
    // 通常は入場直後に Update が回るので同じ結果になるが、Update を挟まずに
    // Render される経路（起動直後の ChangeImmediately など）で前のカメラ姿勢が
    // 1 フレーム見えるのを防ぐ。
    SyncMainCamera(ctx);
  }

  /// @brief シーン退場時にスクリプトへ破棄を通知し、全エンティティとランタイム資源を解放する
  void OnExit(SceneContext&) override {
    // 更新ループ中に生成されて未マージのエンティティも解放対象に含める。
    // ここで取り込まずに捨てると、生成済みのランタイムハンドルが回収されない。
    FlushPendingEntities();

    for (auto& e : entities_) {
        NotifyScriptsDestroy(*e);
    }
    for (auto& e : entities_) {
        ReleaseRuntimeResources(*e);
    }
    entities_.clear();
    pendingEntities_.clear();
    broadphase_.Clear(); // 弱参照だけになった登録を捨てる
    Chaso::ClearEffectParticles();
    // 波紋ハイトマップの窓はシーン共通。次のシーンが原点中心を前提にしていても困らないよう戻す
    Chaso::SetInteractiveWaterCenter(0.0f, 0.0f);
  }

  /// @brief 毎フレームの更新。アニメーション・Transform 同期・ライト・パーティクル・スクリプト・衝突・決着判定を行う
  /// @param sm シーンマネージャー（未使用）
  /// @param ctx シーンコンテキスト
  void Update(SceneManager& sm, SceneContext& ctx) override {
    (void)sm;
    // 内訳表示用。下の UpdateEntities / ResolveCollisions を除いた残りが、
    // アニメーション・Transform 同期・ライト・パーティクル更新などのエンティティ走査の時間
    CHASO_PROFILE_SCOPE("Scene: DataDrivenScene::Update total");
    currentContext_ = &ctx;

#if RC_ENABLE_IMGUI
    // デバッグキーは Debug / Development ビルドだけ（配布用 Release では効かない）
    // F3 キーでコライダーデバッグ描画をトグル
    if (ctx.input && ctx.input->IsKeyTrigger(DIK_F3)) {
        showColliderGizmos_ = !showColliderGizmos_;
    }
    // F4 キーですべてのデバッグ描画をトグル
    if (ctx.input && ctx.input->IsKeyTrigger(DIK_F4)) {
        showAllGizmos_ = !showAllGizmos_;
    }
#endif

    // NativeScriptComponent に Scene/Context 参照を設定
    for (auto& e : entities_) {
        if (auto* nsc = e->GetComponent<NativeScriptComponent>()) {
            nsc->SetScene(this);
            nsc->SetSceneContext(&ctx);
        }
    }

    // === AnimationComponent の更新（Transform 同期より前に実行）===
    for (auto& e : entities_) {
      if (!e->IsVisible() || IsStaticMapCollider(*e)) continue;
      auto* ren = e->GetComponent<ModelRendererComponent>();
      auto* anim = e->GetComponent<AnimationComponent>();
      if (ren && anim && ren->HasModel() && Chaso::IsModelReady(ren->modelHandle)) {
        // クリップを登録しているのに何も再生していなければ、既定クリップから始める
        if (!anim->clips.empty() && anim->currentClip.empty() &&
            !anim->defaultClip.empty() && !anim->pendingRequested_) {
          anim->PlayClip(anim->defaultClip, 0.0f);
        }

        if (anim->pendingRequested_) {
          // --- 名前指定によるクリップ切り替え（スクリプトからの PlayClip）---
          ApplyPendingClip(*anim, *ren);
        } else if (anim->NeedsReattach()) {
          // --- パス / クリップ番号の直接指定（Inspector での変更）---
          if (anim->animationPath.empty() && anim->animIndex <= 0) {
            // モデル内蔵の先頭アニメーション
            Chaso::AttachModelAnimation(ren->modelHandle);
          } else {
            // 外部ファイル、または内蔵の 2 本目以降（glTF の複数クリップ）
            const std::string& srcPath =
                anim->animationPath.empty() ? ren->modelPath : anim->animationPath;
            if (!srcPath.empty()) {
              Chaso::AttachModelAnimation(ren->modelHandle, srcPath, anim->animIndex);
            }
          }
          anim->MarkAttached();
        }

        // クリップ固有の速度・ループ設定を反映する
        float clipSpeed = 1.0f;
        bool clipLoop = true;
        if (const AnimationClip* cur = anim->FindClip(anim->currentClip)) {
          clipSpeed = cur->speed;
          clipLoop = cur->loop;
        }

        // ゲーム時間（タイムスケール・ヒットストップ・スロー込み）で進める
        const float dt = (ctx.IsSimulating() && anim->playing)
            ? Chaso::Time::Get().DeltaTime() * anim->speed * clipSpeed : 0.0f;
        Chaso::UpdateModelAnimation(ren->modelHandle, dt);

        // ワンショット（loop = false）の終了判定。
        // エンジン側の再生は常にループする（ModelObject.cpp の fmod）ため、
        // 尺を超えた時点でこちらから既定クリップへ戻す。
        if (dt > 0.0f && !clipLoop) {
          anim->clipElapsed_ += dt;
          const float duration = Chaso::GetModelAnimationDuration(ren->modelHandle);
          if (duration > 0.0f && anim->clipElapsed_ >= duration) {
            if (!anim->defaultClip.empty() && anim->defaultClip != anim->currentClip) {
              anim->PlayClip(anim->defaultClip);
            } else {
              anim->playing = false; // 戻り先が無い場合はその場で停止
            }
          }
        }
      }
    }

    // TransformComponent の内容を各種対象に同期
    for (auto& e : entities_) {
        if (IsStaticMapCollider(*e)) continue;
        if (auto* tr = e->GetComponent<TransformComponent>()) {
            if (auto* ren = e->GetComponent<ModelRendererComponent>()) {
                if (ren->HasModel() && Chaso::IsModelReady(ren->modelHandle)) {
                    if (auto* modelTr = Chaso::GetModelTransformPtr(ren->modelHandle)) {
                        auto* anim = e->GetComponent<AnimationComponent>();
                        if (anim && anim->attached_ && !Chaso::HasModelSkinData(ren->modelHandle) && !Chaso::HasModelSkeleton(ren->modelHandle) && !e->GetComponent<NativeScriptComponent>()) {
                            // ノードアニメーションの場合はアニメーションがルートの Transform を動かす。
                            // アニメーションのフレームを上書きしないよう、modelTr から
                            // TransformComponent へ読み戻して同期する。
                            tr->SetFromTransform(*modelTr);
                        } else {
                            // スケルタルアニメーション、またはアニメーション無しの場合は TransformComponent がルートを決める
                            *modelTr = tr->ToTransform();
                        }
                    }
                    // ライティングモードの個別設定 (-1 は DirectionalLight に追従)
                    if (ren->lightingMode >= 0) {
                        Chaso::SetModelLightingMode(ren->modelHandle, static_cast<LightingMode>(ren->lightingMode));
                    }
                    Chaso::SetModelColor(ren->modelHandle, ren->color);
                    Chaso::SetModelEnvironmentCoefficient(ren->modelHandle, ren->environmentCoeff);
                    Chaso::SetModelNormalMap(ren->modelHandle, ren->normalMapOverride);
                    Chaso::SetModelRoughnessMap(ren->modelHandle, ren->roughnessMapOverride);
                }
            }
            if (auto* skybox = e->GetComponent<SkyboxComponent>()) {
                if (skybox->HasSkybox()) {
                    if (auto* sTr = Chaso::GetSkyBoxTransformPtr(skybox->skyboxHandle)) {
                        *sTr = tr->ToTransform();
                    }
                    Chaso::SetSkyBoxColor(skybox->skyboxHandle, skybox->color);
                    // プロシージャル空なら見た目の設定を渡す（キューブマップは描画時に必要な分だけ描き直す）
                    if (skybox->procedural && skybox->visible && skybox->IsEnabled() && e->IsVisible()) {
                        Chaso::SetProceduralSky(skybox->sky);
                    }
                }
            }
            if (auto* dirLight = e->GetComponent<DirectionalLightComponent>()) {
                if (dirLight->lightHandle == -1) {
                    dirLight->lightHandle = Chaso::CreateDirectionalLight(Chaso::LightActivateMode::Add);
                }
                if (auto* l = Chaso::GetDirectionalLightPtr(dirLight->lightHandle)) {
                    l->SetColor(dirLight->color);
                    l->SetDirection(dirLight->direction);
                    l->SetIntensity(dirLight->intensity);
                    l->SetAmbient(dirLight->ambientColor, dirLight->ambientIntensity);
                    Chaso::SetDirectionalLightEnabled(dirLight->lightHandle, e->IsVisible() && dirLight->visible && dirLight->IsEnabled());
                }
            }
            if (auto* ptLight = e->GetComponent<PointLightComponent>()) {
                if (ptLight->lightHandle == -1) {
                    ptLight->lightHandle = Chaso::CreatePointLight(Chaso::LightActivateMode::Add);
                }
                if (auto* l = Chaso::GetPointLightPtr(ptLight->lightHandle)) {
                    l->SetColor(ptLight->color);
                    l->SetPosition(tr->position);
                    l->SetIntensity(ptLight->intensity);
                    l->SetRadius(ptLight->radius);
                    l->SetDecay(ptLight->decay);
                    l->SetCastShadow(ptLight->castShadow);
                    l->SetShadowNear(ptLight->shadowNear);
                    l->SetShadowExcludeOwnerId(ptLight->shadowExcludeSelf ? e->GetId() : 0u);
                    l->SetShadowPriority(ptLight->shadowPriority);
                    Chaso::SetPointLightEnabled(ptLight->lightHandle, e->IsVisible() && ptLight->visible && ptLight->IsEnabled());
                }
            }
            if (auto* spLight = e->GetComponent<SpotLightComponent>()) {
                if (spLight->lightHandle == -1) {
                    spLight->lightHandle = Chaso::CreateSpotLight(Chaso::LightActivateMode::Add);
                }
                if (auto* l = Chaso::GetSpotLightPtr(spLight->lightHandle)) {
                    l->SetColor(spLight->color);
                    l->SetPosition(spLight->ResolvePosition(tr->position, tr->rotation));
                    l->SetDirection(spLight->direction);
                    l->SetIntensity(spLight->intensity);
                    l->SetDistance(spLight->distance);
                    l->SetDecay(spLight->decay);
                    l->SetCosAngle(spLight->cosAngle);
                    l->SetCastShadow(spLight->castShadow);
                    l->SetShadowNear(spLight->shadowNear);
                    l->SetShadowExcludeOwnerId(spLight->shadowExcludeSelf ? e->GetId() : 0u);
                    l->SetShadowPriority(spLight->shadowPriority);
                    Chaso::SetSpotLightEnabled(spLight->lightHandle, e->IsVisible() && spLight->visible && spLight->IsEnabled());
                }
            }
            if (auto* arLight = e->GetComponent<AreaLightComponent>()) {
                if (arLight->lightHandle == -1) {
                    arLight->lightHandle = Chaso::CreateAreaLight(Chaso::LightActivateMode::Add);
                }
                if (auto* l = Chaso::GetAreaLightPtr(arLight->lightHandle)) {
                    l->SetColor(arLight->color);
                    l->SetPosition(tr->position);
                    l->SetIntensity(arLight->intensity);
                    l->SetRange(arLight->range);
                    l->SetDecay(arLight->decay);
                    l->SetHalfSize(arLight->halfWidth, arLight->halfHeight);
                    l->SetBasis(arLight->right, arLight->up);
                    l->SetTwoSided(arLight->twoSided);
                    l->SetCastShadow(arLight->castShadow);
                    l->SetShadowNear(arLight->shadowNear);
                    l->SetShadowExcludeOwnerId(arLight->shadowExcludeSelf ? e->GetId() : 0u);
                    l->SetShadowPriority(arLight->shadowPriority);
                    Chaso::SetAreaLightEnabled(arLight->lightHandle, e->IsVisible() && arLight->visible && arLight->IsEnabled());
                }
            }
            if (auto* skydome = e->GetComponent<SkydomeComponent>()) {
                if (skydome->HasSkydome()) {
                    if (auto* sTr = Chaso::GetSkydomeTransformPtr(skydome->skydomeHandle)) {
                        *sTr = tr->ToTransform();
                    }
                    // 乗算カラーを毎フレーム同期する。
                    // Skydome 側のマテリアルは生成時に白で初期化されるため、
                    // ここで押し込まないとシーンから復元した色（特に黒）が反映されない。
                    Chaso::SetSkydomeColor(skydome->skydomeHandle, skydome->color);
                }
            }
            if (auto* pm = e->GetComponent<PrimitiveMeshComponent>()) {
                if (pm->HasMesh()) {
                    if (auto* pmTr = Chaso::GetPrimitiveMeshTransformPtr(pm->meshHandle)) {
                        *pmTr = tr->ToTransform();
                    }
                    // ライティングモードの個別設定 (-1 は DirectionalLight に追従)
                    if (pm->lightingMode >= 0) {
                        Chaso::SetPrimitiveMeshLightingMode(pm->meshHandle, static_cast<LightingMode>(pm->lightingMode));
                    }
                    Chaso::SetPrimitiveMeshEnvironmentCoefficient(pm->meshHandle, pm->environmentCoeff);
                    Chaso::SetPrimitiveMeshNormalMap(pm->meshHandle, pm->normalMapOverride);
                    Chaso::SetPrimitiveMeshRoughnessMap(pm->meshHandle, pm->roughnessMapOverride);
                }
            }
            if (auto* tm = e->GetComponent<TextMeshComponent>()) {
                // 文字列・厚さ・フォント等が変わっていればメッシュを再生成（エディタ編集にも追従）
                EnsureTextMesh(*tm);
                if (tm->HasMesh()) {
                    if (auto* tmTr = Chaso::GetPrimitiveMeshTransformPtr(tm->meshHandle)) {
                        *tmTr = tr->ToTransform();
                    }
                    if (tm->lightingMode >= 0) {
                        Chaso::SetPrimitiveMeshLightingMode(tm->meshHandle, static_cast<LightingMode>(tm->lightingMode));
                    }
                    Chaso::SetPrimitiveMeshEnvironmentCoefficient(tm->meshHandle, tm->environmentCoeff);
                    Chaso::SetPrimitiveMeshNormalMap(tm->meshHandle, tm->normalMapOverride);
                    Chaso::SetPrimitiveMeshRoughnessMap(tm->meshHandle, tm->roughnessMapOverride);
                }
                if (tm->HasOutlineMesh()) {
                    if (auto* olTr = Chaso::GetPrimitiveMeshTransformPtr(tm->outlineMeshHandle)) {
                        *olTr = tr->ToTransform();
                    }
                    ApplyTextMeshOutlineMaterial(*tm); // 色・ライティングの変更を即時反映
                }
            }
            if (auto* water = e->GetComponent<WaterComponent>()) {
                if (water->HasMesh()) {
                    if (auto* wTr = Chaso::GetWaterTransformPtr(water->meshHandle)) {
                        *wTr = tr->ToTransform();
                    }
                    Chaso::SetWaterEnvironmentCoefficient(water->meshHandle, water->environmentCoeff);
                    Chaso::SetWaterCrestTint(water->crestTint);
                    Chaso::SetWaterOceanParams(
                        water->detailStrength, water->choppiness, water->MinDisplacedWavelength(),
                        water->whitecapStrength, water->whitecapCoverage,
                        water->sssColor, water->clarity,
                        water->detailFadeDistance, water->normalTileSize);
                    Chaso::SetWaterRefraction(water->refraction, water->refractionStrength,
                                           water->edgeFade);
                    Chaso::SetFFTOcean(water->ToFFTSettings()); // 毎フレーム渡す（渡さないフレームは FFT を計算しない）
                    Chaso::SetWaterWindRotation(water->WindRotation()); // 主波・詳細波の向き
                    Chaso::SetWaterHaze(water->hazeDistance, water->hazeMax, water->hazeStartDistance);
                    Chaso::SetWaterGlow(water->glowColor);
                    Chaso::SetWaterParams(
                        water->waveHeight, water->waveSpeed, water->waveFreq,
                        water->waveHeight2, water->waveSpeed2, water->waveFreq2,
                        water->waveSteepness,
                        water->shallowColor, water->deepColor,
                        water->fresnelPower, water->specularPower,
                        water->normalScrollSpeed, water->normalStrength);
                }
            }
            if (auto* spr = e->GetComponent<SpriteRendererComponent>()) {
                if (spr->HasSprite()) {
                    // モード切替に追従（World では Size ではなく scale が大きさになる）
                    Chaso::SetSpriteWorldSpace(spr->spriteHandle, spr->IsWorldSpace());
                    Chaso::SetSpriteTransform(spr->spriteHandle, tr->ToTransform());
                    if (!spr->IsWorldSpace()) {
                        Chaso::SetSpriteScreenSize(spr->spriteHandle, spr->size.x, spr->size.y);
                    }
                    Chaso::SetSpriteColor(spr->spriteHandle, spr->color);
                }
            }
        }
    }

    // 水面の累積時間を更新
    waterTime_ += ctx.deltaTime;
    Chaso::SetWaterTime(waterTime_);

    // GPUParticle の更新
    for (auto& e : entities_) {
        if (!e->IsVisible() || !e->IsActive() || IsStaticMapCollider(*e)) continue;
        if (auto* gpu = e->GetComponent<GPUParticleComponent>()) {
            if (gpu->isInitialized && gpu->particleSystem) {
                if (auto* tr = e->GetComponent<TransformComponent>()) {
                    gpu->particleSystem->emitterPosition_ = tr->position;
                }
                if (ctx.camera) {
                    // 編集モードでもパーティクルは動かして見せるが、ゲーム内ポーズ中は止める
                    // 再生中はゲーム時間（スロー・ヒットストップに合わせる）、編集モードでは実時間
                    const float particleDt = ctx.gamePaused ? 0.0f
                        : (ctx.IsPlaying() ? Chaso::Time::Get().DeltaTime() : ctx.deltaTime);
                    gpu->particleSystem->Update(ctx.camera->GetView(), ctx.camera->GetProjection(), particleDt);
                }
            }
        }
    }

    // ゲーム内ポーズ中は 0 で回す（停止・一時停止と同じ扱い）。
    // ポーズメニューのスクリプトだけは ctx.deltaTime（実時間）を直接読んで動く。
    // 再生中はゲーム時間（Chaso::Time。タイムスケール・ヒットストップ・スロー込み）を渡す。
    float updateDt = ctx.IsSimulating() ? Chaso::Time::Get().DeltaTime() : 0.0f;

    // シミュレーション中だけ GameMode を進める。BeginPlay は最初の 1 回だけ呼ぶ
    if (ctx.IsSimulating()) {
        if (gameMode_ && !gameMode_->HasBegunPlay()) {
            gameMode_->BeginPlay(ctx);
            gameMode_->MarkBegunPlay();
        }
        if (gameMode_) {
            gameMode_->Tick(ctx);
        }
    }

    {
      CHASO_PROFILE_SCOPE("Scene: UpdateEntities (all components)");
      UpdateEntities(updateDt);
    }
    {
      // 水しぶき・泡などのエフェクト粒（Entity を使わない）。停止・ポーズ中は updateDt = 0 で止まる
      CHASO_PROFILE_SCOPE("Scene: UpdateEffectParticles");
      Chaso::UpdateEffectParticles(updateDt);
    }
    {
      CHASO_PROFILE_SCOPE("Scene: ResolveCollisions");
      ResolveCollisions();
    }

    // ※ AudioSource の更新（playOnAwake / BGM keep-alive）はここではなく UpdateAudio() で行う。
    //    SceneManager が演出中も含めて毎フレーム呼ぶため、Update が止まっても BGM が切れない。

    // スクリプト更新および物理衝突解決後の最新座標・回転をモデルへ同期
    for (auto& e : entities_) {
        if (IsStaticMapCollider(*e)) continue;
        if (auto* tr = e->GetComponent<TransformComponent>()) {
            if (auto* ren = e->GetComponent<ModelRendererComponent>()) {
                if (ren->HasModel()) {
                    if (auto* modelTr = Chaso::GetModelTransformPtr(ren->modelHandle)) {
                        auto* anim = e->GetComponent<AnimationComponent>();
                        if (anim && anim->attached_ && !Chaso::HasModelSkinData(ren->modelHandle) && !Chaso::HasModelSkeleton(ren->modelHandle) && !e->GetComponent<NativeScriptComponent>()) {
                            tr->SetFromTransform(*modelTr);
                        } else {
                            *modelTr = tr->ToTransform();
                        }
                    }
                }
            }
        }
    }

    // === BoneAttachmentComponent（ボーン追従／ソケット）===
    // アニメーション更新と Transform 同期の後に実行する必要がある。
    // ここより前だと Joint 姿勢が 1 フレーム古くなり、剣が手から遅れて付いてくる。
    UpdateBoneAttachments();

    // === ゲーム結果判定（プレイ中のみ） ===
    // 何をもって決着とするか（死亡・クリア条件、結果の記録）はゲームごとに違うので
    // GameMode::EvaluateOutcome に任せる。エンジンは決着後の余韻と遷移だけを受け持つ。
    // GameMode が返すのはきっかけ名（"cleared" など）。行き先と演出は遷移表（SceneFlow）で引く。
    if (ctx.IsSimulating() && !resultTriggered_ && gameMode_) {
        std::string trigger;
        if (gameMode_->EvaluateOutcome(*this, ctx, trigger)) {
            resultTriggered_ = true;
            resultDelayTimer_ = 0.0f;
            resultTarget_.clear();
            resultTransition_ = SceneTransition::Dissolve;
            SceneFlowResult flow;
            if (!trigger.empty() && SceneFlow::Get().Resolve(sceneName_, trigger, "", flow)) {
                resultTarget_ = flow.target;
                resultTransition_ = ParseSceneTransition(flow.transition);
            }
        }
    }

    // デッドエンティティの削除は判定後に行う（タグを読み取れるようにするため）
    RemoveDeadEntities();

    // シーン遷移ディレイ処理
    if (resultTriggered_ && ctx.IsSimulating()) {
        resultDelayTimer_ += ctx.deltaTime;
        if (!resultChangeRequested_ && resultDelayTimer_ >= kResultDelay_) {
            // スクリプトが自前の演出で遷移する（例: DeathSinkScript が沈みきってから "dive" で
            // Result へ送る）ときは、ここからは要求しない。目印はエンティティの
            // "result_transition_owner" タグ。演出側が失敗したときは演出側が素の遷移へ倒す。
            bool ownedByScript = false;
            for (auto& e : entities_) {
                if (e && e->GetTagInt("result_transition_owner", 0) == 1) { ownedByScript = true; break; }
            }
            if (!ownedByScript && !resultTarget_.empty()) sm.RequestChange(resultTarget_, resultTransition_);
            resultChangeRequested_ = true; // 遷移要求を一度だけ送信（決着演出はフェードアウト中も描画継続！）
        }
    }

    // === Play/Editor カメラ切り替え（F1。Debug / Development ビルドだけ） ===
#if RC_ENABLE_IMGUI
    if (ctx.IsPlaying() && ctx.input && ctx.camera && ctx.input->IsKeyTrigger(DIK_F1)) {
        ctx.camera->SetUseDebug(!ctx.camera->IsUsingDebug());
    }
#endif
    SyncMainCamera(ctx);
  }

  /// @brief シーン内のメインカメラを CameraController へ反映する
  /// @details Update の末尾と OnEnter の両方から呼ぶ。OnEnter で呼ぶことで、
  ///          シーン遷移直後の 1 フレームに前のシーンのカメラ位置が残るのを防ぐ。
  /// @param ctx シーンコンテキスト（camera / app が無ければ何もしない）
  void SyncMainCamera(SceneContext& ctx) {
    if (!ctx.camera || !ctx.app) return;

    // A-05: レベル JSON 側のカメラを優先する。
    // レベルのカメラは "main": true を明示したときだけ isMain が立つので、
    // 1 周目でレベル側を探し、見つからなければシーン JSON 側を採用する。
    // シーン側の isMain を false に書き換えて降格させる手もあるが、
    // isMain は CameraComponent::Serialize() でシーン JSON に焼き付くため、
    // 「探す順番」だけで解決してデータは書き換えない。
    Entity* target = FindMainCamera(true);
    if (!target) target = FindMainCamera(false);
    if (!target) return;

    auto* camComp = target->GetComponent<CameraComponent>();
    auto* camTr = target->GetComponent<TransformComponent>();
    if (!camComp || !camTr) return;

    // 高さ 0（最小化中など）のときはゼロ割りを避けて 16:9 で代用する。
    // プレイ中はカメラ揺れのオフセットを加えて反映し、編集中はデバッグカメラを使う
    const float aspect =
        (ctx.app->height > 0) ? float(ctx.app->width) / ctx.app->height : 16.0f / 9.0f;
    if (ctx.IsPlaying()) {
        ctx.camera->SetMainPosition(Chaso::Add(camTr->position, camComp->shakeOffset));
        ctx.camera->SetMainRotation(camTr->rotation);
        ctx.camera->SetProjection(camComp->fovY, aspect, camComp->nearZ, camComp->farZ);
    } else {
        ctx.camera->SetUseDebug(true);
    }
  }

  /// @brief isMain が立っているカメラを探す
  /// @param fromLevelOnly true ならレベル JSON 由来のエンティティだけを見る
  /// @return 見つかったエンティティ。無ければ nullptr
  Entity* FindMainCamera(bool fromLevelOnly) {
    for (auto& e : entities_) {
        if (!e) continue;
        if (fromLevelOnly != e->HasTag(kLevelEntityTag)) continue;
        auto* camComp = e->GetComponent<CameraComponent>();
        auto* camTr = e->GetComponent<TransformComponent>();
        if (camComp && camTr && camComp->isMain) return e.get();
    }
    return nullptr;
  }

  /// @brief シーンを描画する（背景スプライト → 影 → 3D → 2D の順）
  /// @param ctx シーンコンテキスト
  /// @param cl グラフィックスコマンドリスト
  void Render(SceneContext& ctx, ID3D12GraphicsCommandList* cl) override {
    // スプライト描画（space でレイヤーを振り分ける）
    // 遅延ロードも含むので、どのパスからも同じ処理を使う
    auto drawSpriteLayer = [&](SpriteSpace layer) {
        for (auto& e : entities_) {
            if (!e->IsVisible() || !e->IsActive() || IsStaticMapCollider(*e)) continue;
            auto* spr = e->GetComponent<SpriteRendererComponent>();
            if (!spr || spr->space != layer) continue;

            // エディタで後からパスを設定/変更した場合の遅延ロード（差し替え）
            if (!spr->spritePath.empty() && spr->spritePath != spr->loadedPath) {
                if (spr->HasSprite()) { Chaso::UnloadSprite(spr->spriteHandle); spr->spriteHandle = -1; }
                spr->loadedPath = spr->spritePath;
                spr->spriteHandle = Chaso::LoadSprite(spr->spritePath, ctx);
                if (spr->HasSprite()) {
                    Chaso::SetSpriteWorldSpace(spr->spriteHandle, spr->IsWorldSpace());
                    if (auto* tr = e->GetComponent<TransformComponent>()) {
                        Chaso::SetSpriteTransform(spr->spriteHandle, tr->ToTransform());
                    }
                    if (!spr->IsWorldSpace()) {
                        Chaso::SetSpriteScreenSize(spr->spriteHandle, spr->size.x, spr->size.y);
                    }
                    Chaso::SetSpriteColor(spr->spriteHandle, spr->color);
                }
            }
            if (spr->HasSprite() && spr->visible && spr->IsEnabled()) {
                if (layer == SpriteSpace::World) {
                    Chaso::DrawSprite3D(spr->spriteHandle);
                } else {
                    Chaso::DrawSprite(spr->spriteHandle);
                }
            }
        }
    };

    // ===========================================
    // 背景 2D 描画（常にモデルより後ろ）
    // ===========================================
    // 3D のコマンドはキューに溜まり PreDraw2D でまとめて発行されるため、
    // ここで積んだスプライトは必ず 3D より先に実行される＝モデルの奥に見える。
    // 必ず PreDraw3D より前に行うこと。
    bool hasBehindSprite = false;
    for (auto& e : entities_) {
        if (!e->IsVisible() || !e->IsActive() || IsStaticMapCollider(*e)) continue;
        if (auto* spr = e->GetComponent<SpriteRendererComponent>()) {
            if (spr->space == SpriteSpace::ScreenBehind) { hasBehindSprite = true; break; }
        }
    }
    if (hasBehindSprite) {
        Chaso::PreDraw2DBackground(ctx, cl);
        drawSpriteLayer(SpriteSpace::ScreenBehind);
    }

    // ===========================================
    // シャドウパス
    // ===========================================
    // 1) 平行光源のシャドウマップ（シーン全体を暗くする従来の影）
    // 2) スポットライトごとの影アトラス（灯ごとに深度マップを持ち、壁の向こう側へ光が漏れない）
    //
    // 影を落とす物（影キャスター）は両方のパスで共通。同じ描画を「影を落とすライトの数」だけ繰り返す。
    // excludeEntityId: この識別子のエンティティだけ描かない（0 で全部描く）。
    //                  ライトを持つ本体が自分の光を遮って足元が真っ暗になるのを防ぐ用。
    //
    // 影キャスターの一覧は毎フレーム 1 回だけ組み立てる。
    // 以前はタイルごとに全エンティティを走査し直していた（タグの文字列ハッシュ 2 回＋
    // コンポーネント検索 3 回 × 全エンティティ × 最大 kMaxSpotShadows+1 パス）。
    // 判定結果はパスの途中で変わらないので、一度集めた配列を各パスで再生するだけにする。
    /// @brief 影キャスター 1 エンティティ分の描画対象をまとめた構造体
    struct ShadowCasterEntry {
        uint32_t entityId = 0;                   ///< 元エンティティの ID（ライト本体の除外判定に使う）
        ModelRendererComponent* ren = nullptr;   ///< 描くモデル（無ければ nullptr）
        PrimitiveMeshComponent* pm = nullptr;    ///< 描くプリミティブメッシュ（無ければ nullptr）
        TextMeshComponent* tm = nullptr;         ///< 描く 3D 文字メッシュ（無ければ nullptr）
        NativeScriptComponent* nsc = nullptr;    ///< OnShadowRender を持つスクリプト群（無ければ nullptr）
    };
    static std::vector<ShadowCasterEntry> s_shadowCasters; // 毎フレーム clear して使い回す（再確保しない）
    s_shadowCasters.clear();
    for (auto& e : entities_) {
        if (!e->IsVisible() || !e->IsActive() || IsStaticMapCollider(*e)) continue;
        if (e->GetTagInt("cast_shadow", 1) == 0 || e->GetTagInt("no_shadow", 0) == 1) continue;

        ShadowCasterEntry entry;
        entry.entityId = e->GetId();

        // 影を落とすオブジェクト群（モデルとプリミティブメッシュ）
        if (auto* ren = e->GetComponent<ModelRendererComponent>()) {
            if (ren->HasModel() && ren->visible && ren->IsEnabled()) {
                entry.ren = ren;
            }
        }
        if (auto* pm = e->GetComponent<PrimitiveMeshComponent>()) {
            // 自己発光（アンリット lightingMode == 0：UI 板ポリやエフェクト用）は影を落とさない
            if (pm->lightingMode != 0 && pm->HasMesh() && pm->visible && pm->IsEnabled()) {
                entry.pm = pm;
            }
        }
        if (auto* tm = e->GetComponent<TextMeshComponent>()) {
            if (tm->lightingMode != 0 && tm->HasMesh() && tm->visible && tm->IsEnabled()) {
                entry.tm = tm;
            }
        }
        // スクリプトが自前で描いている 3D ジオメトリ（マップの壁・床、ドアなど）
        if (auto* nsc = e->GetComponent<NativeScriptComponent>()) {
            if (!nsc->scripts.empty()) {
                entry.nsc = nsc;
            }
        }

        if (entry.ren || entry.pm || entry.tm || entry.nsc) {
            s_shadowCasters.push_back(entry);
        }
    }

    // 集めた影キャスターを 1 パス分描く。excludeEntityId のエンティティだけは飛ばす
    auto drawShadowCasters = [&](uint32_t excludeEntityId) {
        for (const auto& c : s_shadowCasters) {
            if (excludeEntityId != 0u && c.entityId == excludeEntityId) continue;

            if (c.ren) {
                // 同じメッシュ・見た目の物は自動でまとめてインスタンス描画（ライト視錐台外は描かない）
                Chaso::DrawModelInstanced(c.ren->modelHandle, c.ren->texOverride);
            }
            if (c.pm) {
                Chaso::DrawPrimitiveMesh(c.pm->meshHandle, c.pm->texOverride);
            }
            if (c.tm) {
                Chaso::DrawPrimitiveMesh(c.tm->meshHandle, c.tm->texOverride);
                // 縁取り分だけ太ったシルエットで影を落とす（Unlit でも形状としては存在するため）
                if (c.tm->HasOutlineMesh()) {
                    Chaso::DrawPrimitiveMesh(c.tm->outlineMeshHandle, -1);
                }
            }
            if (c.nsc) {
                for (auto& entry : c.nsc->scripts) {
                    if (entry.instance) {
                        entry.instance->OnShadowRender();
                    }
                }
            }
        }
        // VirtualEntity（Chaso::CreateModelProxy で置いた見た目だけの物）。castShadow の物だけ描かれる
        Chaso::DrawModelProxies();
        // エフェクト粒（水しぶき・泡・水柱）。以前は 1 粒ずつ PrimitiveMesh として影を落としていた
        Chaso::DrawEffectParticles();
    };

    // --- 1) 平行光源 ---
    Chaso::Matrix4x4 lightViewProj = MakeIdentity4x4();
    Chaso::Vector3 lightDir = {0, -1, 0};
    bool shadowEnabled = false;

    for (auto& e : entities_) {
        if (!e->IsVisible() || !e->IsActive()) continue;
        if (auto* dl = e->GetComponent<DirectionalLightComponent>()) {
            if (dl->IsEnabled() && dl->visible) {
                // DirectionalLight 用の広範囲の正射影（±40 の範囲を near 0.1〜far 100 で覆う）。
                // ライトの向きから pitch / yaw を求め、原点から光の逆方向へ 50 離した位置に置いた
                // カメラの逆行列をビュー行列とする
                float range = 40.0f;
                Chaso::Matrix4x4 proj = MakeOrthographicMatrix(-range, range, range, -range, 0.1f, 100.0f);
                Chaso::Vector3 dir = Normalize(dl->direction);
                float pitch = std::asin(-dir.y);
                float yaw = std::atan2(dir.x, dir.z);
                Chaso::Vector3 rot = {pitch, yaw, 0.0f};
                Chaso::Vector3 pos = {-dir.x * 50.0f, -dir.y * 50.0f, -dir.z * 50.0f}; // シーンの中心から引き戻す
                Chaso::Matrix4x4 world = MakeAffineMatrix({1.0f, 1.0f, 1.0f}, rot, pos);
                Chaso::Matrix4x4 view = Inverse(world);
                lightViewProj = Multiply(view, proj);
                lightDir = dl->direction;
                shadowEnabled = true;
                break;
            }
        }
    }

    ShadowParams sParams;
    sParams.lightViewProjection = lightViewProj;
    sParams.lightDirection = lightDir;
    sParams.bias = 0.01f; // シャドウアクネを防ぐためにバイアスを少し大きめに設定
    sParams.color = {0.0f, 0.0f, 0.0f, 0.5f}; // 色と濃さ
    sParams.shadowMapEnabled = shadowEnabled ? 1 : 0;
    // PCF のタップ間隔（テクセル単位）。大きくするほど影の縁が柔らかくなるが、
    // 広げすぎると接地部分の影が薄れる。0 以下にすると 1 タップ（PCF 無効）になる。
    sParams.pcfRadius = 1.0f;
    // shadowMapTexelSize は RenderContext 側でシャドウマップの実解像度から設定される
    Chaso::UpdateShadowParams(sParams);

    // --- 2) ライトごとの影：影を落とす灯を選ぶ ---
    // 点灯中かつ castShadow なライトを集め、カメラに近い順に最大 kMaxSpotShadows 灯へ
    // アトラスのタイルを割り当てる。残りは shadowIndex = -1（従来通り影なし）。
    //
    // スポットライトは照射方向の透視投影をそのまま焼く。
    // 点光源・面光源は全方位に光るが、キューブマップを持つ代わりに
    // 「ライト位置から真下を向いた広角の透視投影」を 1 枚だけ焼く。
    // 遮蔽物（壁）が垂直なので、ある水平方向が遮られているかは高さに依らない。
    // シェーダ側（SampleOmniShadowDown）が受光点を真下へずらしてからこの 1 枚を引く。
    //
    // 走査するのはエンジンが持っているアクティブなライト一覧で、コンポーネントに限らない。
    // スクリプトが Chaso::CreateSpotLight() 等で直接作ったライトにも同じように影が付く。
    // 位置・向き・角度は GPU へ転送される実ライトの値をそのまま使うのでライティングとずれない。
    /// @brief 影を落とすライトの種類
    enum class ShadowLightKind { Spot, Point, Area };
    /// @brief 影アトラスのタイルを割り当てる候補ライト 1 灯分の情報
    struct ShadowCandidate {
        ShadowLightKind kind = ShadowLightKind::Spot; ///< ライトの種類（どのポインタが有効か）
        Chaso::SpotLightSource* spot = nullptr;   ///< kind == Spot のときの実体
        Chaso::PointLightSource* point = nullptr; ///< kind == Point のときの実体
        Chaso::AreaLightSource* area = nullptr;   ///< kind == Area のときの実体
        uint32_t excludeEntityId = 0; ///< このライトの影を落とさないエンティティ（0 で無し）
        int priority = 0;             ///< 小さいほど優先してタイルを割り当てる
        Chaso::Vector3 position{};
        Chaso::Vector3 direction{};     ///< スポットのみ
        float range = 0.0f;          ///< 到達距離（far クリップ）
        float halfAngle = 0.0f;      ///< 照射半角（ラジアン）
        float shadowNear = 0.05f;
        float distToCamera = 0.0f;

        /// @brief kind に応じた実ライトへ影アトラスのタイル番号を設定する
        /// @param index タイル番号（-1 で影なし）
        void SetShadowIndex(int index) const {
            switch (kind) {
            case ShadowLightKind::Spot:  if (spot)  spot->SetShadowIndex(index);  break;
            case ShadowLightKind::Point: if (point) point->SetShadowIndex(index); break;
            case ShadowLightKind::Area:  if (area)  area->SetShadowIndex(index);  break;
            }
        }
    };
    static std::vector<ShadowCandidate> shadowCandidates; // 毎フレーム clear して使い回す（再確保しない）
    shadowCandidates.clear();
    const Chaso::Vector3 camPos = ctx.camera ? ctx.camera->GetWorldPos() : Chaso::Vector3{0.0f, 0.0f, 0.0f};

    // 点光源・面光源が真下を照らす円錐の半角。広いほど遠くの床まで 1 枚でカバーできるが、
    // タイルの解像度が中心に寄って端が粗くなる。75 度 = 全角 150 度
    constexpr float kOmniShadowHalfAngle = 75.0f * (3.14159265358979323846f / 180.0f);
    // 影を落とすライトは「カメラからこの距離＋そのライトの到達距離」までに限る。
    // 1 灯につきシーン全体の影キャスターをもう一度描くので、画面外のライトに
    // タイルを使わせない（画面に映らないので影が無くても分からない）
    constexpr float kShadowMaxCameraDistance = 25.0f;

    // --- スポットライト ---
    const int activeSpotCount = Chaso::GetActiveSpotLightCount();
    for (int i = 0; i < activeSpotCount; ++i) {
        const int handle = Chaso::GetActiveSpotLightHandleAt(i);
        if (handle < 0) continue;
        auto* src = Chaso::GetSpotLightPtr(handle);
        if (!src) continue;

        const auto& d = src->Data();
        if (!src->IsEnabled() || !src->IsCastShadow() || d.intensity <= 0.0f || d.distance <= 0.0f) {
            src->SetShadowIndex(-1);
            continue;
        }

        const float distToCamera = Chaso::Length(Chaso::Sub(d.position, camPos));
        if (distToCamera - d.distance > kShadowMaxCameraDistance) {
            src->SetShadowIndex(-1);
            continue;
        }

        ShadowCandidate c;
        c.kind = ShadowLightKind::Spot;
        c.priority = src->GetShadowPriority();
        c.spot = src;
        c.excludeEntityId = src->GetShadowExcludeOwnerId();
        c.position = d.position;
        c.direction = d.direction;
        c.range = d.distance;
        // 真横まで開いた円錐は透視投影で表せないので少し内側で止める
        c.halfAngle = std::acos(std::clamp(d.cosAngle, 0.0872f, 0.9999f)); // cos(85 度) 〜 ほぼ 0 度
        c.shadowNear = src->GetShadowNear();
        c.distToCamera = distToCamera;
        shadowCandidates.push_back(c);
    }

    // --- 点光源 ---
    const int activePointCount = Chaso::GetActivePointLightCount();
    for (int i = 0; i < activePointCount; ++i) {
        const int handle = Chaso::GetActivePointLightHandleAt(i);
        if (handle < 0) continue;
        auto* src = Chaso::GetPointLightPtr(handle);
        if (!src) continue;

        const auto& d = src->Data();
        if (!src->IsEnabled() || !src->IsCastShadow() || d.intensity <= 0.0f || d.radius <= 0.0f) {
            src->SetShadowIndex(-1);
            continue;
        }

        const float distToCamera = Chaso::Length(Chaso::Sub(d.position, camPos));
        if (distToCamera - d.radius > kShadowMaxCameraDistance) {
            src->SetShadowIndex(-1);
            continue;
        }

        ShadowCandidate c;
        c.kind = ShadowLightKind::Point;
        c.priority = src->GetShadowPriority();
        c.point = src;
        c.excludeEntityId = src->GetShadowExcludeOwnerId();
        c.position = d.position;
        c.direction = {0.0f, -1.0f, 0.0f}; // 真下向き固定
        c.range = d.radius;
        c.halfAngle = kOmniShadowHalfAngle;
        c.shadowNear = src->GetShadowNear();
        c.distToCamera = distToCamera;
        shadowCandidates.push_back(c);
    }

    // --- 面光源（Tube 含む） ---
    const int activeAreaCount = Chaso::GetActiveAreaLightCount();
    for (int i = 0; i < activeAreaCount; ++i) {
        const int handle = Chaso::GetActiveAreaLightHandleAt(i);
        if (handle < 0) continue;
        auto* src = Chaso::GetAreaLightPtr(handle);
        if (!src) continue;

        const auto& d = src->Data();
        if (!src->IsEnabled() || !src->IsCastShadow() || d.intensity <= 0.0f || d.range <= 0.0f) {
            src->SetShadowIndex(-1);
            continue;
        }

        const float distToCamera = Chaso::Length(Chaso::Sub(d.position, camPos));
        if (distToCamera - d.range > kShadowMaxCameraDistance) {
            src->SetShadowIndex(-1);
            continue;
        }

        ShadowCandidate c;
        c.kind = ShadowLightKind::Area;
        c.priority = src->GetShadowPriority();
        c.area = src;
        c.excludeEntityId = src->GetShadowExcludeOwnerId();
        c.position = d.position;
        c.direction = {0.0f, -1.0f, 0.0f}; // 真下向き固定
        // position は線分／矩形の中心なので、端まで届くぶんを到達距離に足しておく
        // （足りないと far より遠い受光点が判定不能になり、その面光源だけ影が付かなくなる）
        const float areaExtent = (d.halfHeight <= 0.0f)
            ? d.halfWidth
            : std::sqrt(d.halfWidth * d.halfWidth + d.halfHeight * d.halfHeight);
        c.range = d.range + areaExtent;
        c.halfAngle = kOmniShadowHalfAngle;
        c.shadowNear = src->GetShadowNear();
        c.distToCamera = distToCamera;
        shadowCandidates.push_back(c);
    }

    // 優先度（小さいほど優先） → カメラに近い順。
    // 敵が大量に湧いてもプレイヤーや紐のライトがタイルからあふれないようにする
    std::stable_sort(shadowCandidates.begin(), shadowCandidates.end(),
                     [](const ShadowCandidate& a, const ShadowCandidate& b) {
                         if (a.priority != b.priority) return a.priority < b.priority;
                         return a.distToCamera < b.distToCamera;
                     });

    // 先頭から kMaxSpotShadows 灯にタイルを割り当て、ライト視点の ViewProj を定数バッファへ詰める。
    // あふれたライトは影なし（shadowIndex = -1）にする
    SpotShadowCB spotShadowCB;
    spotShadowCB.count = 0;
    for (size_t i = 0; i < shadowCandidates.size(); ++i) {
        auto& c = shadowCandidates[i];
        if (i >= static_cast<size_t>(kMaxSpotShadows)) {
            c.SetShadowIndex(-1);
            continue;
        }

        // 円錐がぴったり収まるよう少しだけ余裕を持たせた正方形の視錐台（透視投影が破綻しないよう 170 度で頭打ち）。
        // near は 0.01 以上、far の半分以下に収めて深度精度を確保する
        constexpr float kMaxShadowFov = 170.0f * (3.14159265358979323846f / 180.0f);
        const float fov = (std::min)(c.halfAngle * 2.0f * 1.02f, kMaxShadowFov);
        const float farZ = c.range;
        const float nearZ = std::clamp(c.shadowNear, 0.01f, (std::max)(farZ * 0.5f, 0.01f));

        // ライト視点の View：position と direction からカメラと同じ規約（X→Y 回転）で構築
        const Chaso::Vector3 dir = (Chaso::Length(c.direction) > 1e-4f) ? Normalize(c.direction) : Chaso::Vector3{0.0f, -1.0f, 0.0f};
        const float pitch = std::asin(std::clamp(-dir.y, -1.0f, 1.0f));
        const float yaw = std::atan2(dir.x, dir.z);
        const Chaso::Vector3 lightScale = {1.0f, 1.0f, 1.0f};
        const Chaso::Vector3 lightRot = {pitch, yaw, 0.0f};
        Chaso::Matrix4x4 lightWorld = MakeAffineMatrix(lightScale, lightRot, c.position);
        Chaso::Matrix4x4 lightView = Inverse(lightWorld);
        Chaso::Matrix4x4 lightProj = MakePerspectiveFovMatrix(fov, 1.0f, nearZ, farZ);

        auto& entry = spotShadowCB.entries[i];
        entry.lightViewProjection = Multiply(lightView, lightProj);
        entry.nearZ = nearZ;
        entry.farZ = farZ;
        entry.tanHalfFov = std::tan(fov * 0.5f);
        entry.lightPosition = c.position;

        c.SetShadowIndex(static_cast<int>(i));
        ++spotShadowCB.count;
    }
    // 影の調整値（ワールド単位。マップのタイルが 2m なので数 cm 程度）。
    // シャドウパスは裏面を描く方式（second-depth）なので、光の当たっている面が
    // 自分の深度で影になること（シャドウアクネ）が起きない。そのためバイアスは
    // 「遮蔽物の裏側にどれだけ光が回り込むか」だけを決める＝小さめでよい。
    spotShadowCB.bias = 0.005f;     // 定数バイアス
    spotShadowCB.slopeBias = 0.5f;  // 斜面バイアス：光に対して斜めな面ほど強く効く
    spotShadowCB.pcfRadius = 1.0f;  // 縁の柔らかさ（テクセル単位）

    // RenderContext の準備（CommandList の設定・フレーム毎の一時 CB 確保）は PreDraw3D で行われるため先に呼ぶ
    Chaso::PreDraw3D(ctx, cl);

    // --- 2) スポットライト影：タイルごとに深度を描く ---
    // UpdateSpotShadowParams は BeginSpotShadowAtlas に成功したときだけ呼ぶ。
    // 失敗（＝アトラスが使えない）なら b7 は PreDraw3D が入れた count = 0 のままになり、
    // シェーダ側は「遮蔽なし」として扱う（描いていないアトラスを参照しない）
    CHASO_PROFILE_SCOPE("Scene: Render after PreDraw3D (to end of Scene::Render)");
    if (spotShadowCB.count > 0 && Chaso::BeginSpotShadowAtlas()) {
        Chaso::UpdateSpotShadowParams(spotShadowCB); // PreDraw3D の後に呼ぶこと
        for (uint32_t i = 0; i < spotShadowCB.count; ++i) {
            const auto& c = shadowCandidates[i];
            Chaso::BeginSpotShadowTile(static_cast<int>(i));
            drawShadowCasters(c.excludeEntityId);
            Chaso::Execute3DCommands(); // このタイルへ深度を書く
            Chaso::EndSpotShadowTile();
        }
        Chaso::EndSpotShadowAtlas();
    }

    // --- 1) 平行光源のシャドウパス ---
    if (shadowEnabled) {
        Chaso::BeginShadowPass();
        drawShadowCasters(0u);
        Chaso::Execute3DCommands(); // シャドウパスのコマンドを実行
        Chaso::EndShadowPass();
    }

    // --- 2) マスクパス（インタラクトできる物などの輪郭強調用シルエット） ---
    //
    // 強調するかどうかは各スクリプトが OnMaskRender の中で判断する（強調中だけ描く）。
    // ここでは毎フレーム必ずパスを回してマスク RT をクリアしておく。そうしないと
    // 「強調が終わったのに前フレームのシルエットが残る」ことになる。
    //
    // 置き場所はシャドウパスの直後で固定。Execute3DCommands は「その時点までに
    // 積まれた全ての 3D コマンド」を流すので、メイン 3D の Draw を積む前でなければ
    // シーン全体がマスクとして描かれてしまう。
    if (Chaso::BeginMaskPass()) {
        for (auto& e : entities_) {
            if (!e || e->IsPendingDestroy() || !e->IsVisible() || !e->IsActive()) continue;
            if (auto* nsc = e->GetComponent<NativeScriptComponent>()) {
                for (auto& entry : nsc->scripts) {
                    if (entry.instance) {
                        entry.instance->OnMaskRender();
                    }
                }
            }
        }
        Chaso::Execute3DCommands();
        Chaso::EndMaskPass();
    }

    // ===========================================
    // 3D 描画
    // ===========================================

    // Entity コンポーネントを持つモデル・スカイボックス・天球の描画
    for (auto& e : entities_) {
        if (!e->IsVisible() || !e->IsActive() || IsStaticMapCollider(*e)) continue; // 静的壁・穴、非表示、非アクティブ時はスキップ

        if (auto* skybox = e->GetComponent<SkyboxComponent>()) {
            if (skybox->HasSkybox() && skybox->visible && skybox->IsEnabled()) {
                Chaso::DrawSkyBox(skybox->skyboxHandle);
            }
        }
        if (auto* skydome = e->GetComponent<SkydomeComponent>()) {
            if (skydome->HasSkydome() && skydome->visible && skydome->IsEnabled()) {
                Chaso::DrawSkydome(skydome->skydomeHandle, skydome->texOverride);
            }
        }
        if (auto* ren = e->GetComponent<ModelRendererComponent>()) {
            if (ren->HasModel() && ren->visible && ren->IsEnabled()) {
                // "Block" という名前のモデルだけはガラス表現用の 2 パス描画にする
                if (e->Name() == "Block") {
                    Chaso::DrawModelGlassTwoPass(ren->modelHandle, ren->texOverride);
                } else {
                    // 同じメッシュ・見た目の物は自動でまとめてインスタンス描画＋視錐台カリング
                    // （半透明・スキニングは内部で従来の DrawModel に回る）
                    Chaso::DrawModelInstanced(ren->modelHandle, ren->texOverride);
                }
                // スケルトンのデバッグ表示
                if (auto* anim = e->GetComponent<AnimationComponent>()) {
                    if (anim->showSkeleton && anim->IsEnabled()) {
                        Chaso::DrawModelSkeleton(ren->modelHandle);
                    }
                }
            }
        }
        if (auto* pm = e->GetComponent<PrimitiveMeshComponent>()) {
            if (pm->HasMesh() && pm->visible && pm->IsEnabled()) {
                // 描画方法はエンティティ名ではなくコンポーネントの drawStyle で決める
                switch (pm->drawStyle) {
                case PrimitiveDrawStyle::Water:
                    Chaso::DrawPrimitiveMeshWater(pm->meshHandle, pm->texOverride);
                    break;
                case PrimitiveDrawStyle::WaterColumn:
                    Chaso::DrawPrimitiveMeshWaterColumn(pm->meshHandle, pm->texOverride);
                    break;
                default:
                    Chaso::DrawPrimitiveMesh(pm->meshHandle, pm->texOverride);
                    break;
                }
            }
        }
        if (auto* tm = e->GetComponent<TextMeshComponent>()) {
            if (tm->HasMesh() && tm->visible && tm->IsEnabled()) {
                Chaso::DrawPrimitiveMesh(tm->meshHandle, tm->texOverride);
                if (tm->HasOutlineMesh()) {
                    Chaso::DrawPrimitiveMesh(tm->outlineMeshHandle, -1);
                }
            }
        }
        if (auto* water = e->GetComponent<WaterComponent>()) {
            if (water->HasMesh() && water->visible && water->IsEnabled()) {
                Chaso::DrawWater(water->meshHandle, water->normalMapHandle);
            }
        }
        // ※ スクリプトの OnRender() はここでは呼ばない。
        //    2D パス（下の PreDraw2D 以降）で 1 フレームに 1 回だけ呼ぶ規約。
        //    3D パスでも呼ぶと二重描画になる。
    }

    // VirtualEntity（Chaso::CreateModelProxy で置いた見た目だけの物）。BVH で視錐台カリングしてまとめて描く
    Chaso::DrawModelProxies();
    // エフェクト粒（水しぶき・泡・水柱）。種類ごとにまとめて描く（水は奥→手前）
    Chaso::DrawEffectParticles();

    // NativeScript の OnRender3D（エンティティを持たない 3D の粒など。深度テストあり）
    if (ctx.IsPlaying()) {
      for (auto& e : entities_) {
        if (!e || e->IsPendingDestroy() || !e->IsActive()) continue;
        if (auto* nsc = e->GetComponent<NativeScriptComponent>()) {
          for (auto& entry : nsc->scripts) {
            if (entry.instance) entry.instance->OnRender3D();
          }
        }
      }
    }

    // ワールド空間スプライト（深度テストありで 3D キューに積む）
    // モデルと同じキューに入るので、任意のモデルとモデルの間に挟まる
    drawSpriteLayer(SpriteSpace::World);

    // GPUParticle の描画
    for (auto& e : entities_) {
        if (!e->IsVisible() || !e->IsActive()) continue;
        if (auto* gpu = e->GetComponent<GPUParticleComponent>()) {
            if (gpu->isInitialized && gpu->particleSystem) {
                gpu->particleSystem->Render(ctx, cl);
            }
        }
    }

    // === ギズモ描画（オーバーレイ: モデルの上に常に描画） ===
    Chaso::BeginOverlay3D();
    DrawLightGizmos(selectedEntityId_);
    DrawCameraGizmos(selectedEntityId_, float(ctx.app->width) / ctx.app->height);
    DrawColliderGizmos(selectedEntityId_);

    // スクリプト独自の当たり判定ギズモ（敵の感知範囲・視界など）。
    // ColliderComponent のギズモと同じ条件（F3 / F4 / 選択中）で表示する。
    if (showColliderGizmos_ || showAllGizmos_) {
        for (auto& e : entities_) {
            if (!e || e->IsPendingDestroy() || !e->IsActive()) continue;
            if (auto* nsc = e->GetComponent<NativeScriptComponent>()) {
                for (auto& entry : nsc->scripts) {
                    if (entry.instance) entry.instance->OnColliderDebugRender();
                }
            }
        }
    } else if (selectedEntityId_ != 0) {
        if (auto e = FindEntityById(selectedEntityId_)) {
            if (auto* nsc = e->GetComponent<NativeScriptComponent>()) {
                for (auto& entry : nsc->scripts) {
                    if (entry.instance) entry.instance->OnColliderDebugRender();
                }
            }
        }
    }

    // スクリプト独自のデバッグ描画。F4 で全エンティティ、それ以外は選択中のエンティティだけ
    if (showAllGizmos_) {
        for (auto& e : entities_) {
            if (!e || e->IsPendingDestroy() || !e->IsActive()) continue;
            if (auto* nsc = e->GetComponent<NativeScriptComponent>()) {
                for (auto& entry : nsc->scripts) {
                    if (entry.instance) entry.instance->OnDebugRender();
                }
            }
        }
    } else if (selectedEntityId_ != 0) {
        if (auto e = FindEntityById(selectedEntityId_)) {
            if (auto* nsc = e->GetComponent<NativeScriptComponent>()) {
                for (auto& entry : nsc->scripts) {
                    if (entry.instance) entry.instance->OnDebugRender();
                }
            }
        }
    }

    Chaso::EndOverlay3D();

    // ===========================================
    // 2D 描画
    // ===========================================
    Chaso::PreDraw2D(ctx, cl);

    // Entity コンポーネントのスプライト描画（前景：モデルより手前）
    drawSpriteLayer(SpriteSpace::Screen);

    // Entity コンポーネントの文字列描画（スプライトの上に重ねる）
    for (auto& e : entities_) {
        if (!e->IsVisible() || !e->IsActive() || IsStaticMapCollider(*e)) continue;
        if (auto* txt = e->GetComponent<TextRendererComponent>()) {
            if (!txt->visible || !txt->IsEnabled()) continue;
            EnsureTextFont(*txt); // エディタでフォント/サイズを変えた場合の再ロード
            if (!txt->HasFont() || txt->text.empty()) continue;
            Chaso::Vector2 pos{0.0f, 0.0f};
            if (auto* tr = e->GetComponent<TransformComponent>()) {
                pos = {tr->position.x, tr->position.y};
            }
            Chaso::DrawString(txt->fontHandle, txt->text, pos, txt->color, txt->scale,
                           txt->align, txt->lineSpacing);
        }
    }

    // NativeScript の OnRender（HUD 描画など、コマンドリストが開いた状態で実行）
    if (ctx.IsPlaying()) {
        for (auto& e : entities_) {
            if (!e || e->IsPendingDestroy() || !e->IsActive()) continue;
            if (auto* nsc = e->GetComponent<NativeScriptComponent>()) {
                for (auto& entry : nsc->scripts) {
                    if (entry.instance) {
                        entry.instance->OnRender();
                    }
                }
            }
        }
    }
  }

  /// @brief ポストプロセス後のオーバーレイ（ポーズメニュー等）。スクリプトの OnOverlayRender を呼ぶ
  /// @param ctx シーンコンテキスト
  /// @param cl グラフィックスコマンドリスト
  /// @details Render() と同じフレームの続きなので BeginFrame はせず、2D 用のステートだけ張り直す。
  ///          プレイ中以外は何もしない。
  void RenderOverlay(SceneContext& ctx, ID3D12GraphicsCommandList* cl) override {
    if (!ctx.IsPlaying()) return;

    // 描くものが無ければステートも触らない（ポストプロセスの出力をそのまま残す）
    bool any = false;
    for (auto& e : entities_) {
        if (!e || e->IsPendingDestroy() || !e->IsActive()) continue;
        if (e->GetComponent<NativeScriptComponent>()) { any = true; break; }
    }
    if (!any) return;

    Chaso::ResumeDraw2D(ctx, cl);
    for (auto& e : entities_) {
        if (!e || e->IsPendingDestroy() || !e->IsActive()) continue;
        if (auto* nsc = e->GetComponent<NativeScriptComponent>()) {
            for (auto& entry : nsc->scripts) {
                if (entry.instance) {
                    entry.instance->OnOverlayRender();
                }
            }
        }
    }
  }

  ~DataDrivenScene() override = default;

  // =================================================================
  // 保存 / 読み込み / バックアップ
  // =================================================================

  /// @brief 現在のシーン状態を JSON ファイルへ保存する
  /// @return 書き込みに成功したら true
  /// @note レベル／マップ由来や transient・no_save タグのエンティティは保存しない
  bool Save() override {
    FlushPendingEntities();
    nlohmann::json root;
    root["sceneName"] = sceneName_;
    nlohmann::json entitiesJson = nlohmann::json::array();
    for (auto& e : entities_) {
      if (!e) continue;
      // レベル JSON やマップローダー由来の動的エンティティはシーン JSON へ書き出さない。
      // 実体はマップ／レベル側にあるので、ここへ写すと保存のたびに複製が増えてしまう。
      if (e->HasTag(kLevelEntityTag) || e->HasTag("from_level")) continue;
      if (e->HasTag("is_wall") || e->HasTag("is_hole") || e->HasTag("is_door") || e->HasTag("is_special_door")) continue;
      if (e->HasTag("transient") || e->HasTag("no_save")) continue;
      entitiesJson.push_back(e->Serialize());
    }
    root["entities"] = entitiesJson;

    // 保存先ディレクトリが無ければ作ってから書き出す
    std::filesystem::path p(filePath_);
    if (p.has_parent_path()) {
      std::filesystem::create_directories(p.parent_path());
    }

    std::ofstream ofs(filePath_);
    if (!ofs.is_open()) {
      Log::Print("[DataDrivenScene] Failed to save: " + filePath_);
      return false;
    }
    ofs << root.dump(2);
    Log::Print("[DataDrivenScene] Saved: " + filePath_);
    return true;
  }

  /// @brief シーン JSON（と設定されていればレベル JSON）からエンティティを読み込む
  /// @return 読み込みに成功したら true（ファイルが無い・開けない・パース失敗なら false）
  /// @note 既存のエンティティは破棄し、GameMode も作り直す
  bool Load() {
    entities_.clear();
    broadphase_.Clear();
    Chaso::ClearEffectParticles();
    Chaso::SetInteractiveWaterCenter(0.0f, 0.0f); // 波紋ハイトマップの窓を原点中心へ戻す（シーン共通のため）
    gameMode_ = GameModeBase::Create(sceneName_); // GameMode のリセット（Application 側のファクトリで作る）

    if (!std::filesystem::exists(filePath_)) {
      Log::Print("[DataDrivenScene] File not found: " + filePath_);
      return false;
    }

    std::ifstream ifs(filePath_);
    if (!ifs.is_open()) {
      Log::Print("[DataDrivenScene] Failed to open: " + filePath_);
      return false;
    }

    nlohmann::json root;
    try {
      ifs >> root;
    } catch (const nlohmann::json::exception& e) {
      Log::Print("[DataDrivenScene] JSON parse error: " + std::string(e.what()));
      return false;
    }

    // シーン JSON のエンティティを復元する
    if (root.contains("entities")) {
      for (auto& ej : root["entities"]) {
        auto entity = std::make_shared<Entity>();
        entity->Deserialize(ej);
        entities_.push_back(entity);
      }
    }

    // 追加のレベルデータ（Blender 出力）があれば、そのエンティティとスポーン情報を取り込む
    if (!levelDataPath_.empty()) {
      LevelLoader loader;
      if (loader.LoadFromFile(levelDataPath_)) {
        auto loaded = loader.TakeEntities();

        // A-05: レベル由来のエンティティに印を付ける。
        // ・Save() でシーン JSON へ二重に書き出さないため
        //   （レベル側の実体はレベル JSON なので、シーンに写すと保存ごとに増える）
        // ・SyncMainCamera がレベル側のカメラを優先するため
        for (auto& e : loaded) {
          if (e) e->SetTag(kLevelEntityTag, 1);
        }

        entities_.insert(entities_.end(), loaded.begin(), loaded.end());

        // 最初のプレイヤースポーン地点を "player" という名前のエンティティに反映
        const auto& playerSpawns = loader.GetPlayerSpawns();
        if (!playerSpawns.empty()) {
          const auto& playerData = playerSpawns[0];
          for (auto& e : entities_) {
            if (e && e->GetName() == "player") {
              if (auto* tr = e->GetComponent<TransformComponent>()) {
                tr->position = playerData.translation;
                tr->rotation = playerData.rotation;
              }
              break;
            }
          }
        }

        // 敵キャラの発生処理
        const auto& enemySpawns = loader.GetEnemySpawns();
        for (const auto& enemyData : enemySpawns) {
          std::string entName = enemyData.fileName.empty() ? "Enemy" : enemyData.fileName;
          auto enemy = std::make_shared<Entity>(entName);

          auto& tr = enemy->AddComponent<TransformComponent>();
          tr.position = enemyData.translation;
          tr.rotation = enemyData.rotation;

          enemy->AddComponent<NativeScriptComponent>();
          // どのスクリプトを載せるかはゲームごとに違うので GameMode に任せる
          if (gameMode_) gameMode_->OnLevelEnemySpawned(*enemy, entName);

          entities_.push_back(std::move(enemy));
        }
      }
    }

    Log::Print("[DataDrivenScene] Loaded: " + filePath_ +
               " (" + std::to_string(entities_.size()) + " entities)");
    return true;
  }

  /// @brief シーン JSON ファイルのパスを取得する
  /// @return ファイルパス
  const std::string& FilePath() const { return filePath_; }

  /// @brief シーン名を変更する
  /// @param name 新しいシーン名
  void SetSceneName(const std::string& name) { sceneName_ = name; }

  /// @brief 追加で読み込むレベルデータ JSON のパスを設定する
  /// @param path レベルデータ JSON のパス（空なら読み込まない）
  void SetLevelDataPath(const std::string& path) { levelDataPath_ = path; }

  /// @brief 現在の全エンティティをシリアライズしてメモリへバックアップする
  void BackupState() {
      backupJson_.clear();
      for (auto& e : entities_) {
          if (e) {
              backupJson_.push_back(e->Serialize());
          }
      }
  }

  /// @brief メモリ上のバックアップからエンティティを復元する
  /// @param ctx シーンコンテキスト（復元後のランタイム資源の初期化に使う）
  /// @note バックアップが空なら何もしない
  void RestoreState(SceneContext& ctx) {
      if (backupJson_.empty()) return;

      // スクリプトの後始末はモデル等のハンドルを解放する前に行う。
      // 逆順だと OnDestroy から見えるハンドルが既に -1 になっていて、
      // 描画側に残した上書き設定などを片付けられない。
      for (auto& e : entities_) {
          NotifyScriptsDestroy(*e);
      }
      for (auto& e : entities_) {
          ReleaseRuntimeResources(*e);
      }
      entities_.clear();
      pendingEntities_.clear();
      broadphase_.Clear();
      Chaso::ClearEffectParticles();
      Chaso::SetInteractiveWaterCenter(0.0f, 0.0f); // 波紋ハイトマップの窓を原点中心へ戻す
      gameMode_ = GameModeBase::Create(sceneName_); // GameMode のリセット（Application 側のファクトリで作る）

      // バックアップから作り直し、ランタイム資源と結果判定の状態を初期化する
      for (auto& ej : backupJson_) {
          auto entity = std::make_shared<Entity>();
          entity->Deserialize(ej);
          entities_.push_back(entity);
      }

      for (auto& e : entities_) {
          InitializeRuntimeResources(*e, ctx);
      }
      resultTriggered_ = false;
      resultChangeRequested_ = false;
      resultDelayTimer_ = 0.0f;
  }

  /// @brief 動的に生成したエンティティのランタイムリソースを初期化する
  /// @param e 対象エンティティ
  /// @note Update 中に保持したコンテキストを使うため、一度も Update していなければ何もしない
  void InitDynamicEntityRuntime(Entity& e) override {
      if (currentContext_) {
          InitializeRuntimeResources(e, *currentContext_);
      }
  }

  /// @brief 動的に生成したエンティティのランタイムリソースを解放する
  /// @param e 対象エンティティ
  void ReleaseDynamicEntityRuntime(Entity& e) override {
      ReleaseRuntimeResources(e);
  }

private:
  /// @brief レベル JSON 由来のエンティティに付ける印
  /// @details Save() の除外と、SyncMainCamera の優先判定に使う
  static constexpr const char* kLevelEntityTag = "from_level";

  std::string sceneName_;     ///< シーン名（遷移キー）
  std::string filePath_;      ///< シーン JSON のパス
  std::string levelDataPath_; ///< Blender からエクスポートした追加レベルデータのパス
  float waterTime_ = 0.0f; ///< 水面アニメーション用累積時間
  nlohmann::json backupJson_; ///< メモリ上へのバックアップ用

  // ゲーム結果判定用
  bool resultTriggered_ = false;       ///< 結果判定がトリガーされたか
  bool resultChangeRequested_ = false; ///< シーン遷移要求が送信されたか
  float resultDelayTimer_ = 0.0f;      ///< 遷移までのディレイタイマー
  std::string resultTarget_;          ///< 遷移先シーン名
  SceneTransition resultTransition_ = SceneTransition::Dissolve; ///< 遷移演出（遷移表の値）
  static constexpr float kResultDelay_ = 2.5f; ///< 結果確定からシーン遷移までの待機時間（秒）

  /// @brief TextRendererComponent のフォントを設定に合わせてロード（変更があれば差し替え）
  /// @param txt 対象のテキストコンポーネント
  static void EnsureTextFont(TextRendererComponent& txt) {
      if (!txt.NeedsReload()) return;
      if (txt.fontHandle >= 0) {
          Chaso::UnloadFont(txt.fontHandle);
          txt.fontHandle = -1;
      }
      txt.loadedPath = txt.fontPath;
      txt.loadedSize = txt.fontSize;
      if (txt.fontPath.empty() || txt.fontSize <= 0.0f) return;
      txt.fontHandle = Chaso::LoadFont(txt.fontPath, txt.fontSize, txt.atlasSize);
      // 失敗しても loadedPath/Size を更新済みなので毎フレーム再試行はしない
  }

  /// @brief TextMeshComponent の生成済みメッシュへマテリアル設定（色・光沢・UV 等）を書き込む
  /// @param tm 対象の 3D 文字コンポーネント
  static void ApplyTextMeshMaterial(TextMeshComponent& tm) {
      if (!tm.HasMesh()) return;
      if (auto* mat = Chaso::GetPrimitiveMeshMaterialPtr(tm.meshHandle)) {
          mat->color = tm.color;
          if (tm.lightingMode >= 0) {
              Chaso::SetPrimitiveMeshLightingMode(tm.meshHandle, static_cast<LightingMode>(tm.lightingMode));
          } else {
              Chaso::ClearPrimitiveMeshLightingModeOverride(tm.meshHandle);
          }
          mat->shininess = tm.shininess;
          mat->environmentCoefficient = tm.environmentCoeff;
          // UV 変換行列: 対角成分にタイリング、平行移動成分（4 行目）にオフセットを入れる
          mat->uvTransform = MakeIdentity4x4();
          mat->uvTransform.m[0][0] = tm.uvTiling.x;
          mat->uvTransform.m[1][1] = tm.uvTiling.y;
          mat->uvTransform.m[3][0] = tm.uvOffset.x;
          mat->uvTransform.m[3][1] = tm.uvOffset.y;
      }
      Chaso::SetPrimitiveMeshNormalMap(tm.meshHandle, tm.normalMapOverride);
      Chaso::SetPrimitiveMeshRoughnessMap(tm.meshHandle, tm.roughnessMapOverride);
      ApplyTextMeshOutlineMaterial(tm);
  }

  /// @brief 縁取りシェルのマテリアル（色・ライティング）を書き込む
  /// @param tm 対象の 3D 文字コンポーネント
  static void ApplyTextMeshOutlineMaterial(TextMeshComponent& tm) {
      if (!tm.HasOutlineMesh()) return;
      if (auto* mat = Chaso::GetPrimitiveMeshMaterialPtr(tm.outlineMeshHandle)) {
          mat->color = tm.outlineColor;
          mat->shininess = tm.shininess;
          mat->environmentCoefficient = 0.0f;
          mat->uvTransform = MakeIdentity4x4();
      }
      if (tm.outlineUnlit) {
          Chaso::SetPrimitiveMeshLightingMode(tm.outlineMeshHandle, LightingMode::None);
      } else if (tm.lightingMode >= 0) {
          Chaso::SetPrimitiveMeshLightingMode(tm.outlineMeshHandle, static_cast<LightingMode>(tm.lightingMode));
      } else {
          Chaso::ClearPrimitiveMeshLightingModeOverride(tm.outlineMeshHandle);
      }
  }

  /// @brief TextMeshComponent のメッシュを設定に合わせて（再）生成する
  /// @details 文字列・フォント・サイズ・厚さ・許容誤差・揃え・行間のいずれかが
  ///          生成時と異なる場合のみ作り直す。失敗しても builtDesc を更新するので
  ///          毎フレーム再試行はしない（設定を変えれば再度試みる）。
  /// @param tm 対象の 3D 文字コンポーネント
  static void EnsureTextMesh(TextMeshComponent& tm) {
      const bool rebuildMain = tm.NeedsRebuild();
      if (!rebuildMain && !tm.NeedsOutlineRebuild()) return;

      if (rebuildMain) {
          if (tm.meshHandle >= 0) {
              Chaso::UnloadPrimitiveMesh(tm.meshHandle);
              tm.meshHandle = -1;
          }
          tm.builtDesc = tm.MakeDesc();
          tm.built = true;
          tm.info = {};
          tm.meshHandle = Chaso::GenerateTextMesh(tm.builtDesc, tm.texOverride, &tm.info);
      }

      // 縁取りシェルは本体と同じ desc から作るので、本体を作り直したときも必ず作り直す
      if (tm.outlineMeshHandle >= 0) {
          Chaso::UnloadPrimitiveMesh(tm.outlineMeshHandle);
          tm.outlineMeshHandle = -1;
      }
      tm.builtOutlineEnabled = tm.outlineEnabled;
      tm.builtOutlineWidth = tm.outlineWidth;
      tm.outlineInfo = {};
      if (tm.meshHandle >= 0 && tm.outlineEnabled && tm.outlineWidth > 0.0f) {
          tm.outlineMeshHandle = Chaso::GenerateTextMeshOutline(
              tm.builtDesc, tm.outlineWidth, tm.outlineColor, tm.outlineUnlit, &tm.outlineInfo);
      }
      ApplyTextMeshMaterial(tm);
  }

  /// @brief PlayClip() で要求されたクリップ切り替えを適用する
  /// @param anim 対象の AnimationComponent
  /// @param ren 同じエンティティの ModelRendererComponent（モデル未ロードでないこと）
  /// @details パース結果は Chaso::LoadAnimationFile 側でキャッシュされるため、
  ///          同じクリップへの再切り替えでファイル I/O は発生しない。
  void ApplyPendingClip(AnimationComponent& anim, ModelRendererComponent& ren) {
    const AnimationClip* clip = anim.FindClip(anim.pendingClip_);
    if (!clip) {
      // 未登録のクリップ名。要求だけ捨てて現在の再生を続ける
      anim.pendingRequested_ = false;
      return;
    }

    const std::string& src = clip->path.empty() ? ren.modelPath : clip->path;
    if (src.empty()) {
      anim.pendingRequested_ = false;
      return;
    }

    if (anim.currentClip.empty() || anim.pendingBlend_ <= 0.0f) {
      // 初回、またはブレンド無し指定
      Chaso::AttachModelAnimation(ren.modelHandle, src, clip->index);
    } else {
      Chaso::CrossfadeModelAnimation(ren.modelHandle, src, clip->index, anim.pendingBlend_);
    }

    anim.currentClip = anim.pendingClip_;
    anim.clipElapsed_ = 0.0f;
    anim.playing = true;
    anim.pendingRequested_ = false;

    // Inspector 側の直接指定経路と食い違わないよう、適用内容を書き戻しておく。
    // これを省くと次フレームに NeedsReattach() が真になり、クリップが上書きされる。
    anim.animationPath = clip->path;
    anim.animIndex = clip->index;
    anim.MarkAttached();
  }

  /// @brief ボーン追従（ソケット）の更新
  /// @details BoneAttachmentComponent を持つエンティティのモデルを、
  ///          追従先エンティティのスケルトンの Joint に貼り付ける。
  ///          描画行列を直接上書きするので、Transform 同期より後に呼ぶこと。
  void UpdateBoneAttachments() {
    for (auto& e : entities_) {
      auto* ba = e->GetComponent<BoneAttachmentComponent>();
      if (!ba) continue;
      auto* ren = e->GetComponent<ModelRendererComponent>();
      if (!ren || !ren->HasModel()) continue;

      // 追従を止める条件。上書き中だった場合のみ解除して Transform 基準に戻す
      auto releaseOverride = [&]() {
        if (ba->overrideActive_) {
          Chaso::ClearModelWorldOverride(ren->modelHandle);
          ba->overrideActive_ = false;
        }
      };

      if (!ba->IsEnabled() || ba->targetGuid == 0) { releaseOverride(); continue; }

      auto target = FindEntityByGuid(ba->targetGuid);
      if (!target) { releaseOverride(); continue; }
      auto* tRen = target->GetComponent<ModelRendererComponent>();
      auto* tTr = target->GetComponent<TransformComponent>();
      if (!tRen || !tTr || !tRen->HasModel() || !Chaso::IsModelReady(tRen->modelHandle)) {
        releaseOverride();
        continue;
      }

      // Joint 姿勢（スケルトン空間＝追従先モデルのローカル）
      Chaso::Matrix4x4 joint = MakeIdentity4x4();
      if (!ba->jointName.empty()) {
        // Joint 名が見つからない場合は単位行列のまま＝追従先の原点に付く
        Chaso::GetModelJointMatrix(tRen->modelHandle, ba->jointName, joint);
      }

      // オフセット → Joint → 追従先ワールド の順に合成する（行ベクトル規約）
      const Chaso::Matrix4x4 offset =
          MakeAffineMatrix(ba->offsetScale, ba->offsetRotation, ba->offsetPosition);
      const Chaso::Matrix4x4 world =
          Multiply(offset, Multiply(joint, tTr->GetWorldMatrix()));

      Chaso::SetModelWorldOverride(ren->modelHandle, world);
      ba->overrideActive_ = true;
    }
  }

  /// @brief 全コンポーネントを型名付きで ComponentFactory に登録する
  /// @note JSON の型名からコンポーネントを生成するために必要。コンストラクタから一度だけ呼ばれる
  static void RegisterAllComponents() {
    Entity::ComponentFactory::Register<TransformComponent>("TransformComponent");
    Entity::ComponentFactory::Register<ModelRendererComponent>("ModelRendererComponent");
    Entity::ComponentFactory::Register<SpriteRendererComponent>("SpriteRendererComponent");
    Entity::ComponentFactory::Register<TextRendererComponent>("TextRendererComponent");
    Entity::ComponentFactory::Register<CameraComponent>("CameraComponent");
    Entity::ComponentFactory::Register<DirectionalLightComponent>("DirectionalLightComponent");
    Entity::ComponentFactory::Register<PointLightComponent>("PointLightComponent");
    Entity::ComponentFactory::Register<SpotLightComponent>("SpotLightComponent");
    Entity::ComponentFactory::Register<AreaLightComponent>("AreaLightComponent");
    Entity::ComponentFactory::Register<ColliderComponent>("ColliderComponent");
    Entity::ComponentFactory::Register<AnimationComponent>("AnimationComponent");
    Entity::ComponentFactory::Register<BoneAttachmentComponent>("BoneAttachmentComponent");
    Entity::ComponentFactory::Register<PrimitiveMeshComponent>("PrimitiveMeshComponent");
    Entity::ComponentFactory::Register<TextMeshComponent>("TextMeshComponent");
    Entity::ComponentFactory::Register<SkyboxComponent>("SkyboxComponent");
    Entity::ComponentFactory::Register<SkydomeComponent>("SkydomeComponent");
    Entity::ComponentFactory::Register<WaterComponent>("WaterComponent");
    Entity::ComponentFactory::Register<RigidbodyComponent>("RigidbodyComponent");
    Entity::ComponentFactory::Register<NativeScriptComponent>("NativeScriptComponent");
    Entity::ComponentFactory::Register<GPUParticleComponent>("GPUParticleComponent");
    Entity::ComponentFactory::Register<AudioSourceComponent>("AudioSourceComponent");
    Entity::ComponentFactory::Register<AudioListenerComponent>("AudioListenerComponent");
  }

  /// @brief エンティティの各コンポーネントが使う描画・音声などのランタイム資源を生成する
  /// @param e 対象エンティティ
  /// @param ctx シーンコンテキスト（スプライト・パーティクルの生成に使う）
  /// @details JSON から復元した設定値（パス・色・ライト値など）をもとにハンドルを作る。
  ///          対になる解放処理は ReleaseRuntimeResources。
  void InitializeRuntimeResources(Entity& e, SceneContext& ctx) {
      if (auto* ren = e.GetComponent<ModelRendererComponent>()) {
          if (!ren->modelPath.empty()) ren->modelHandle = Chaso::LoadModel(ren->modelPath);
          if (!ren->texturePath.empty()) ren->texOverride = Chaso::LoadTex(ren->texturePath);
          if (!ren->normalMapPath.empty()) ren->normalMapOverride = Chaso::LoadTex(ren->normalMapPath);
          if (!ren->roughnessMapPath.empty()) ren->roughnessMapOverride = Chaso::LoadTex(ren->roughnessMapPath);
      }
      if (auto* pm = e.GetComponent<PrimitiveMeshComponent>()) {
          if (!pm->texturePath.empty()) pm->texOverride = Chaso::LoadTex(pm->texturePath);
          if (!pm->normalMapPath.empty()) pm->normalMapOverride = Chaso::LoadTex(pm->normalMapPath);
          if (!pm->roughnessMapPath.empty()) pm->roughnessMapOverride = Chaso::LoadTex(pm->roughnessMapPath);

          // 呼び出し側（弾の水しぶき等のスクリプト）が先にメッシュを作ってから
          // InitDynamicEntityRuntime を呼ぶことがある。以前はここで無条件に作り直しており、
          // 先に作られたメッシュが参照を失ってシーン終了まで解放されなかった（弾 1 発ごとにリーク）。
          // テクスチャ指定が無ければ既存のメッシュをそのまま使い、あれば古い方を解放してから作り直す。
          const bool hasValidMesh =
              pm->meshHandle >= 0 && Chaso::GetPrimitiveMeshMaterialPtr(pm->meshHandle) != nullptr;
          if (hasValidMesh && pm->texOverride >= 0) {
              Chaso::UnloadPrimitiveMesh(pm->meshHandle);
              pm->meshHandle = -1;
          }
          // 形状ごとに既定サイズのメッシュを生成する（大きさは Transform の scale で調整する）
          if (pm->meshHandle < 0 || !hasValidMesh) {
              switch (pm->type) {
                  case PrimitiveType::Sphere: pm->meshHandle = Chaso::GenerateSphere(1.0f, pm->texOverride); break;
                  case PrimitiveType::Box: pm->meshHandle = Chaso::GenerateBox(1.0f, 1.0f, 1.0f, pm->texOverride); break;
                  case PrimitiveType::Plane: pm->meshHandle = Chaso::GeneratePlane(10.0f, 10.0f, pm->texOverride); break;
                  case PrimitiveType::Cylinder: pm->meshHandle = Chaso::GenerateCylinder(1.0f, 1.0f, pm->texOverride); break;
                  case PrimitiveType::Cone: pm->meshHandle = Chaso::GenerateCone(1.0f, 1.0f, pm->texOverride); break;
                  case PrimitiveType::Torus: pm->meshHandle = Chaso::GenerateTorus(1.0f, 0.3f, pm->texOverride); break;
                  case PrimitiveType::Capsule: pm->meshHandle = Chaso::GenerateCapsule(0.5f, 1.0f, pm->texOverride); break;
              }
          }
          if (pm->meshHandle >= 0) {
              if (auto* mat = Chaso::GetPrimitiveMeshMaterialPtr(pm->meshHandle)) {
                  mat->color = pm->color;
                  // -1 は DirectionalLight 追従。マテリアルへは書かず描画時に解決する
                  if (pm->lightingMode >= 0) {
                      Chaso::SetPrimitiveMeshLightingMode(pm->meshHandle, static_cast<LightingMode>(pm->lightingMode));
                  }
                  mat->shininess = pm->shininess;
                  mat->uvTransform = MakeIdentity4x4();
                  mat->uvTransform.m[0][0] = pm->uvTiling.x;
                  mat->uvTransform.m[1][1] = pm->uvTiling.y;
                  mat->uvTransform.m[3][0] = pm->uvOffset.x;
                  mat->uvTransform.m[3][1] = pm->uvOffset.y;
              }
          }
      }
      if (auto* tm = e.GetComponent<TextMeshComponent>()) {
          if (!tm->texturePath.empty()) tm->texOverride = Chaso::LoadTex(tm->texturePath);
          if (!tm->normalMapPath.empty()) tm->normalMapOverride = Chaso::LoadTex(tm->normalMapPath);
          if (!tm->roughnessMapPath.empty()) tm->roughnessMapOverride = Chaso::LoadTex(tm->roughnessMapPath);
          tm->built = false;
          EnsureTextMesh(*tm);
      }
      // ライトは生成してコンポーネントの設定値を初期値として書き込む（以降の同期は Update で行う）
      if (auto* dl = e.GetComponent<DirectionalLightComponent>()) {
          dl->lightHandle = Chaso::CreateDirectionalLight(Chaso::LightActivateMode::Add);
          if (dl->lightHandle >= 0) {
              if (auto* ptr = Chaso::GetDirectionalLightPtr(dl->lightHandle)) {
                  ptr->Data().color = dl->color;
                  ptr->Data().direction = dl->direction;
                  ptr->Data().intensity = dl->intensity;
                  ptr->Data().ambientColor = dl->ambientColor;
                  ptr->Data().ambientIntensity = dl->ambientIntensity;
              }
          }
      }
      if (auto* pl = e.GetComponent<PointLightComponent>()) {
          pl->lightHandle = Chaso::CreatePointLight(Chaso::LightActivateMode::Add);
          if (pl->lightHandle >= 0) {
              if (auto* ptr = Chaso::GetPointLightPtr(pl->lightHandle)) {
                  ptr->Data().color = {pl->color.x, pl->color.y, pl->color.z, pl->color.w};
                  ptr->Data().radius = pl->radius;
                  ptr->Data().intensity = pl->intensity;
                  ptr->Data().decay = pl->decay;
              }
          }
      }
      if (auto* sl = e.GetComponent<SpotLightComponent>()) {
          sl->lightHandle = Chaso::CreateSpotLight(Chaso::LightActivateMode::Add);
          if (sl->lightHandle >= 0) {
              if (auto* ptr = Chaso::GetSpotLightPtr(sl->lightHandle)) {
                  ptr->Data().color = {sl->color.x, sl->color.y, sl->color.z, sl->color.w};
                  ptr->Data().distance = sl->distance;
                  ptr->Data().intensity = sl->intensity;
                  ptr->Data().decay = sl->decay;
                  ptr->Data().direction = sl->direction;
                  ptr->Data().cosAngle = sl->cosAngle;
              }
          }
      }
      if (auto* al = e.GetComponent<AreaLightComponent>()) {
          al->lightHandle = Chaso::CreateAreaLight(Chaso::LightActivateMode::Add);
          if (al->lightHandle >= 0) {
              if (auto* ptr = Chaso::GetAreaLightPtr(al->lightHandle)) {
                  ptr->Data().color = {al->color.x, al->color.y, al->color.z, al->color.w};
                  ptr->Data().intensity = al->intensity;
                  ptr->Data().range = al->range;
                  ptr->Data().decay = al->decay;
                  ptr->Data().twoSided = al->twoSided;
                  ptr->Data().halfWidth = al->halfWidth;
                  ptr->Data().halfHeight = al->halfHeight;
                  ptr->SetBasis(al->right, al->up);
              }
          }
      }
      if (auto* sb = e.GetComponent<SkyboxComponent>()) {
          if (sb->procedural) sb->skyboxHandle = Chaso::CreateProceduralSkyBox();
          else if (!sb->skyboxPath.empty()) sb->skyboxHandle = Chaso::CreateSkyBox(sb->skyboxPath);
      }
      if (auto* sd = e.GetComponent<SkydomeComponent>()) {
          // テクスチャは texturePath を優先し、無ければ skydomePath を使う
          int initTex = -1;
          if (!sd->texturePath.empty()) initTex = Chaso::LoadTex(sd->texturePath);
          else if (!sd->skydomePath.empty()) initTex = Chaso::LoadTex(sd->skydomePath);
          sd->texOverride = initTex;
          sd->skydomeHandle = Chaso::GenerateSkydomeEx(initTex);
          // 生成直後のマテリアルは白なので、復元した乗算カラーを反映しておく
          Chaso::SetSkydomeColor(sd->skydomeHandle, sd->color);
      }
      if (auto* spr = e.GetComponent<SpriteRendererComponent>()) {
          if (!spr->spritePath.empty()) spr->spriteHandle = Chaso::LoadSprite(spr->spritePath, ctx);
          spr->loadedPath = spr->spritePath;
      }
      if (auto* txt = e.GetComponent<TextRendererComponent>()) {
          EnsureTextFont(*txt);
      }
      if (auto* water = e.GetComponent<WaterComponent>()) {
          int normalMap = -1;
          if (!water->normalMapPath.empty()) {
              // 法線マップは色ではなく方向ベクトルなので sRGB 変換を掛けてはいけない。
              // 既定の srgb=true で読むと 0.5（=法線 0）が 0.21 に化け、水面全体の法線が
              // 一方向へ傾いてしまう。
              normalMap = Chaso::LoadTex(water->normalMapPath, /*srgb=*/false);
              water->normalMapHandle = normalMap;
          }
          water->meshHandle = Chaso::GenerateWaterPlane(
              water->planeWidth, water->planeHeight, water->segments, normalMap);
      }
      if (auto* gpu = e.GetComponent<GPUParticleComponent>()) {
          if (gpu->particleSystem) {
              gpu->particleSystem->SetTexture(gpu->texturePath);
              gpu->particleSystem->Initialize(ctx);
              gpu->isInitialized = true;
          }
      }
      if (auto* audio = e.GetComponent<AudioSourceComponent>()) {
          // クリップのロードのみ。playOnAwake の発火は UpdateAudio() が
          // Playing 状態を見て行う（エディタの停止操作中に ctx.playState がまだ
          // Playing のまま RestoreState → ここが呼ばれるため、ここで鳴らすと誤発火する）
          audio->LoadClips();
      }
  }

public:
  /// @brief AudioSourceComponent の毎フレーム更新（SceneManager::Update から毎フレーム呼ばれる）
  /// @details スクリプトから Play() された音の後始末、再生開始時の playOnAwake 発火、
  ///          BGM の keep-alive、3D 音響のリスナー／音源位置の更新をまとめて行う。
  ///          Update() の後に呼ばれるので、再生中に生成されたエンティティ（弾など）も同じフレームで拾える。
  /// @param ctx シーンコンテキスト
  void UpdateAudio(SceneContext& ctx) override {
      FlushPendingEntities(); // Update を挟まずに生成されたエンティティも拾う
      const bool playing = (ctx.playState == PlayState::Playing);
      const bool paused  = (ctx.playState == PlayState::Paused);
      const float dt = ctx.deltaTime;

      // エディタの一時停止中は BGM 以外の音（ボイス・環境音・SE）を一時停止する。
      // ゲーム側のポーズメニューは AudioEngine::SetPaused() を使う（こちらとは独立）
      AudioEngine::Get().SetEditorPaused(paused);

      // リスナーは音源より先に更新する（このフレームに Play() される 3D 音の初期定位に使われる）
      UpdateAudioListener(ctx, playing, dt);

      for (auto& e : entities_) {
          if (!e || e->IsPendingDestroy()) continue;
          auto* audio = e->GetComponent<AudioSourceComponent>();
          if (!audio) continue;
          audio->LoadClips(); // Inspector でパスを差し替えた場合の遅延ロード
          if (!e->IsActive() || !audio->IsEnabled()) {
              audio->Silence();
              continue;
          }
          audio->Tick(playing, paused, dt);
      }
  }

private:
  /// @brief 3D 音響のリスナー（聞き手）を更新する
  /// @details 有効な AudioListenerComponent を持つアクティブなエンティティがあれば、最初に見つかった
  ///          1 つを使う。無ければ描画中のカメラ（編集モードならエディタカメラ）が聞き手になる。
  ///          編集モードでは速度を 0 にして、カメラを飛ばしてもドップラーがかからないようにする。
  /// @param ctx シーンコンテキスト
  /// @param playing プレイ中か
  /// @param dt 前フレームからの経過時間（秒）
  void UpdateAudioListener(SceneContext& ctx, bool playing, float dt) {
      const Chaso::Matrix4x4* cameraView = ctx.camera ? &ctx.camera->GetView() : nullptr;
      for (auto& e : entities_) {
          if (!e || e->IsPendingDestroy() || !e->IsActive()) continue;
          auto* listener = e->GetComponent<AudioListenerComponent>();
          if (!listener) continue;
          if (!listener->IsEnabled()) {
              listener->ResetMotion();
              continue;
          }
          auto* tr = e->GetComponent<TransformComponent>();
          if (!tr) continue;
          listener->Tick(*tr, cameraView, playing, dt);
          return;
      }
      if (cameraView) {
          AudioEngine::Get().SetListenerFromView(*cameraView, playing ? dt : 0.0f);
      }
  }

  /// @brief エンティティに付いているスクリプトへ OnDestroy() を通知して破棄する
  /// @details ランタイムリソースの解放より先に呼ぶ。NativeScriptComponent 側で
  ///          scripts をクリアするため、後続の Entity 破棄で二重に呼ばれることはない。
  /// @param e 対象エンティティ
  void NotifyScriptsDestroy(Entity& e) {
      if (auto* nsc = e.GetComponent<NativeScriptComponent>()) {
          nsc->DestroyAllScripts();
      }
  }

  /// @brief エンティティの各コンポーネントが持つランタイム資源を解放し、ハンドルを -1 に戻す
  /// @param e 対象エンティティ
  /// @note InitializeRuntimeResources の対。スクリプトへの破棄通知（NotifyScriptsDestroy）より後に呼ぶ
  void ReleaseRuntimeResources(Entity& e) {
      if (auto* ren = e.GetComponent<ModelRendererComponent>()) {
          if (ren->modelHandle >= 0) { Chaso::UnloadModel(ren->modelHandle); ren->modelHandle = -1; }
      }
      if (auto* pm = e.GetComponent<PrimitiveMeshComponent>()) {
          if (pm->meshHandle >= 0) { Chaso::UnloadPrimitiveMesh(pm->meshHandle); pm->meshHandle = -1; }
      }
      if (auto* tm = e.GetComponent<TextMeshComponent>()) {
          if (tm->meshHandle >= 0) { Chaso::UnloadPrimitiveMesh(tm->meshHandle); tm->meshHandle = -1; }
          if (tm->outlineMeshHandle >= 0) { Chaso::UnloadPrimitiveMesh(tm->outlineMeshHandle); tm->outlineMeshHandle = -1; }
          tm->built = false;
      }
      if (auto* dl = e.GetComponent<DirectionalLightComponent>()) {
          if (dl->lightHandle >= 0) { Chaso::DestroyDirectionalLight(dl->lightHandle); dl->lightHandle = -1; }
      }
      if (auto* pl = e.GetComponent<PointLightComponent>()) {
          if (pl->lightHandle >= 0) { Chaso::DestroyPointLight(pl->lightHandle); pl->lightHandle = -1; }
      }
      if (auto* sl = e.GetComponent<SpotLightComponent>()) {
          if (sl->lightHandle >= 0) { Chaso::DestroySpotLight(sl->lightHandle); sl->lightHandle = -1; }
      }
      if (auto* al = e.GetComponent<AreaLightComponent>()) {
          if (al->lightHandle >= 0) { Chaso::DestroyAreaLight(al->lightHandle); al->lightHandle = -1; }
      }
      if (auto* sb = e.GetComponent<SkyboxComponent>()) {
          if (sb->skyboxHandle >= 0) { Chaso::UnloadSkyBox(sb->skyboxHandle); sb->skyboxHandle = -1; }
      }
      if (auto* sd = e.GetComponent<SkydomeComponent>()) {
          if (sd->skydomeHandle >= 0) { Chaso::UnloadSkydome(sd->skydomeHandle); sd->skydomeHandle = -1; }
      }
      if (auto* spr = e.GetComponent<SpriteRendererComponent>()) {
          if (spr->spriteHandle >= 0) { Chaso::UnloadSprite(spr->spriteHandle); spr->spriteHandle = -1; }
          spr->loadedPath.clear();
      }
      if (auto* txt = e.GetComponent<TextRendererComponent>()) {
          if (txt->fontHandle >= 0) { Chaso::UnloadFont(txt->fontHandle); txt->fontHandle = -1; }
          txt->loadedPath.clear();
          txt->loadedSize = 0.0f;
      }
      if (auto* water = e.GetComponent<WaterComponent>()) {
          if (water->meshHandle >= 0) { Chaso::UnloadWater(water->meshHandle); water->meshHandle = -1; }
      }
      if (auto* gpu = e.GetComponent<GPUParticleComponent>()) {
          if (gpu->particleSystem) {
              gpu->particleSystem->Finalize();
          }
          gpu->isInitialized = false;
      }
      if (auto* audio = e.GetComponent<AudioSourceComponent>()) {
          // SE は止め、BGM は keep-alive を外すだけ（次のシーンが同じ曲なら継続）
          audio->ReleaseRuntime();
      }
  }
};

} // namespace Chaso
