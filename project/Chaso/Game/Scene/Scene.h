#pragma once
#include <d3d12.h>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>
#include "AppConfig.h"
#include "ECS/Entity.h"
#include "ECS/NativeScriptComponent.h"
#include "ECS/ColliderBroadphase.h"
#include "ECS/PhysicsQuery.h"
#include "Common/Math/MathTypes.h"
#include "Common/SceneContext.h"
#include "../Framework/GameModeBase.h"

namespace Chaso {
/// @class Scene
/// @brief ゲームシーンの基底抽象クラス
/// @details 全てのゲームシーン（タイトル、ゲーム本編、リザルトなど）はこのクラスを継承して実装する。
///          シーンのライフサイクル（入場・退場・更新・描画）を定義する。
class Scene {
public:
  virtual ~Scene() = default;

  /// @brief シーン名を取得する
  /// @return シーン名（文字列リテラル）
  virtual const char *Name() const = 0;

  /// @brief シーンに遷移した瞬間に呼び出される
  /// @param ctx シーンコンテキスト
  virtual void OnEnter(SceneContext &) {}

  /// @brief シーンから離れる瞬間に呼び出される
  /// @param ctx シーンコンテキスト
  virtual void OnExit(SceneContext &) {}

  class SceneManager; ///< 前方宣言

  /// @brief シーンの更新処理
  /// @param sm シーンマネージャー（シーン遷移要求に使用）
  /// @param ctx シーンコンテキスト
  virtual void Update(SceneManager &sm, SceneContext &ctx) = 0;

  /// @brief シーンの描画処理
  /// @param ctx シーンコンテキスト
  /// @param cl グラフィックスコマンドリスト
  virtual void Render(SceneContext &ctx, ID3D12GraphicsCommandList *cl) = 0;

  /// @brief ポストプロセス後のオーバーレイ描画（2D のみ）
  /// @param ctx シーンコンテキスト
  /// @param cl グラフィックスコマンドリスト
  /// @details App がポストプロセスの最終出力をレンダーターゲットにしたあとで呼ぶ。
  ///          画面効果の影響を受けない UI（ポーズメニュー等）をここで描く。
  ///          既定では何もしない。
  virtual void RenderOverlay(SceneContext &, ID3D12GraphicsCommandList *) {}

  /// @brief オーディオ（AudioSourceComponent）の毎フレーム更新
  /// @param ctx シーンコンテキスト
  /// @details SceneManager が、シーン遷移の演出中（FadeIn / GrayscaleIntro など
  ///          Update() を止めている期間）も含めて毎フレーム必ず呼ぶ。
  ///          BGM は「持ち主が毎フレーム keep-alive を送る」方式なので、
  ///          Update() の中で行うとゲームを止めた瞬間に BGM が切れてしまう。
  virtual void UpdateAudio(SceneContext &) {}

  /// @brief シーンに属するエンティティのリストを取得
  /// @return エンティティ一覧（pendingEntities_ にある未マージ分は含まない）
  const std::vector<std::shared_ptr<Entity>>& GetEntities() const { return entities_; }

  /// @brief 新しいエンティティを生成してシーンに追加する
  /// @param name エンティティの名前
  /// @return 生成したエンティティ
  /// @details UpdateEntities のループ中に呼び出しても安全。
  ///          エンティティは pendingEntities_ に追加され、FlushPendingEntities() で
  ///          entities_ にマージされる。
  std::shared_ptr<Entity> CreateEntity(const std::string& name) {
      auto e = std::make_shared<Entity>(name);
      pendingEntities_.push_back(e);
      return e;
  }

  /// @brief pendingEntities_ に溜まった新規エンティティを entities_ にマージする
  /// @details UpdateEntities のループ完了後に呼ぶこと
  void FlushPendingEntities() {
      if (!pendingEntities_.empty()) {
          entities_.insert(entities_.end(),
                           std::make_move_iterator(pendingEntities_.begin()),
                           std::make_move_iterator(pendingEntities_.end()));
          pendingEntities_.clear();
      }
  }

  /// @brief ID でエンティティを削除マーク（次フレームで除去）
  /// @param entityId エンティティの ID
  void RemoveEntity(uint32_t entityId) {
      for (auto& e : entities_) {
          if (e && e->GetId() == entityId) {
              e->Destroy();
              break;
          }
      }
  }

  /// @brief 破棄マークされたエンティティを実際に除去する
  /// @details 除去するエンティティのランタイムリソースも ReleaseDynamicEntityRuntime で解放する。
  ///          スクリプトの DestroyAllScripts は呼ばない点が RemoveDeadEntities と異なる。
  void CleanupDestroyedEntities() {
      broadphase_.MarkDirty();
      entities_.erase(
          std::remove_if(entities_.begin(), entities_.end(),
              [this](const std::shared_ptr<Entity>& e) {
                  if (e && e->IsPendingDestroy()) {
                      ReleaseDynamicEntityRuntime(*e);
                      return true;
                  }
                  return false;
              }),
          entities_.end());
  }

  // ============================================================
  // エディタ用スナップショット（Undo / Redo / コピー＆ペースト）
  // ============================================================

  /// @brief 構築済みのエンティティをそのままシーンへ追加する
  /// @param e 追加するエンティティ（Deserialize 済みでもよい）
  /// @details CreateEntity と同様に pendingEntities_ 経由で追加するため、
  ///          更新ループ中に呼んでも安全。
  void AddEntity(std::shared_ptr<Entity> e) {
      if (e) pendingEntities_.push_back(std::move(e));
  }

  /// @brief シーン内の全エンティティを JSON 配列としてスナップショット化する
  /// @return エンティティ JSON の配列
  /// @details Undo 履歴用。破棄予定のエンティティは含めない。
  nlohmann::json CaptureEntitiesSnapshot() {
      FlushPendingEntities();
      nlohmann::json arr = nlohmann::json::array();
      for (auto& e : entities_) {
          if (!e || e->IsPendingDestroy()) continue;
          arr.push_back(e->Serialize());
      }
      return arr;
  }

  /// @brief スナップショットからシーンのエンティティを復元する
  /// @param snapshot CaptureEntitiesSnapshot() の戻り値
  /// @details 後始末の順序は OnExit / RestoreState と揃えて
  ///          「スクリプトへ通知 → ランタイムリソース解放」とする。
  ///          先に解放するとスクリプトの OnDestroy から解放済みハンドルを触りうる。
  void RestoreEntitiesSnapshot(const nlohmann::json& snapshot) {
      if (!snapshot.is_array()) return;

      // 既存エンティティを「スクリプト通知 → ランタイム解放」の順で後始末して空にする
      for (auto& e : entities_) {
          if (!e) continue;
          if (auto* nsc = e->GetComponent<NativeScriptComponent>()) {
              nsc->DestroyAllScripts();
          }
      }
      for (auto& e : entities_) {
          if (e) ReleaseDynamicEntityRuntime(*e);
      }
      entities_.clear();
      pendingEntities_.clear();
      broadphase_.MarkDirty();

      // スナップショットからエンティティを作り直し、全員そろってからランタイムを初期化する
      for (auto& ej : snapshot) {
          auto entity = std::make_shared<Entity>();
          entity->Deserialize(ej);
          entities_.push_back(std::move(entity));
      }
      for (auto& e : entities_) {
          if (e) InitDynamicEntityRuntime(*e);
      }
  }

  /// @brief 選択中のライトエンティティのギズモ（ワイヤフレーム）を描画する
  /// @param selectedEntityId 選択中のエンティティ ID（0 なら描画しない）
  /// @details PreDraw3D ～ PreDraw2D の間で呼ぶ必要がある
  void DrawLightGizmos(uint32_t selectedEntityId = 0);

  /// @brief 選択中のカメラエンティティの Frustum ギズモを描画する
  /// @param selectedEntityId 選択中のエンティティ ID（0 なら描画しない）
  /// @param aspect アスペクト比
  void DrawCameraGizmos(uint32_t selectedEntityId = 0, float aspect = 16.0f / 9.0f);

  /// @brief 選択中のコライダーエンティティのギズモを描画する
  /// @param selectedEntityId 選択中のエンティティ ID（0 なら描画しない）
  void DrawColliderGizmos(uint32_t selectedEntityId = 0);

  /// @brief 選択中のエンティティ ID を設定する
  /// @param id 選択するエンティティ ID（0 は未選択）
  void SetSelectedEntityId(uint32_t id) { selectedEntityId_ = id; }
  /// @brief 選択中のエンティティ ID を取得する
  /// @return 選択中のエンティティ ID（0 は未選択）
  uint32_t GetSelectedEntityId() const { return selectedEntityId_; }

  /// @brief 全コライダーのデバッグ描画フラグを設定する
  /// @param show true で全コライダーを描画する
  void SetShowColliderGizmos(bool show) { showColliderGizmos_ = show; }
  /// @brief 全コライダーのデバッグ描画フラグを取得する
  /// @return 全コライダーを描画するなら true
  bool GetShowColliderGizmos() const { return showColliderGizmos_; }

  /// @brief GameMode の取得
  /// @return このシーンの GameMode（所有権は Scene が持つ）
  GameModeBase* GetGameMode() const { return gameMode_.get(); }

  /// @brief 現在の SceneContext を取得する
  /// @return 現在フレームの SceneContext（未設定なら nullptr）
  SceneContext* GetContext() const { return currentContext_; }

  // ============================================================
  // 当たり判定付き移動（キャラクターコントローラー用）
  // ============================================================

  /// @brief 指定エンティティのコライダーを testPos に置いたとき、
  ///        他のブロッキングコライダーと重なるかを判定する
  /// @param self 判定対象のエンティティ（自身は除外される）
  /// @param testPos self の TransformComponent::position をこの値に置き換えて判定する
  /// @param skin コライダーを内側に縮める余裕量（m）。床や壁と面が接した状態で
  ///             引っかかるのを防ぐため、既定で 0.05 だけ小さく判定する
  /// @param hitOut 重なった相手のエンティティを受け取る（不要なら nullptr）
  /// @return 重なっていれば true
  /// @note isTrigger のコライダー、無効なコライダーは無視する
  bool TestBlockingOverlap(Entity* self, const Chaso::Vector3& testPos,
                           float skin = 0.05f, Entity** hitOut = nullptr);

  /// @brief 壁抜け（トンネリング）しない移動を行う
  /// @param self 移動させるエンティティ
  /// @param delta このフレームの移動量（速度×deltaTime）
  /// @param maxStep 1 回の判定で進む最大距離(m)。これを壁の最小厚みより小さく保つことで
  ///                高速移動時でも「飛び越え」が起きない。既定 0.1m
  /// @param skin TestBlockingOverlap に渡す余裕量
  /// @return 実際に移動した量（壁に阻まれた分は差し引かれる）
  /// @details delta を maxStep 以下に分割し、各ステップで X→Z→Y の順に
  ///          軸ごとに移動を試す。ブロックされた軸だけを取り消すため、
  ///          斜め移動で壁に当たっても壁に沿ってスライドする。
  ///          既にめり込んでいる場合はその軸の移動を許可して脱出できるようにする。
  Chaso::Vector3 MoveWithCollision(Entity* self, const Chaso::Vector3& delta,
                                float maxStep = 0.1f, float skin = 0.05f);

  /// @brief box と重なる可能性のある「有効なコライダーを持つエンティティ」を列挙する（BVH による粗い判定）
  /// @tparam Callback void(Entity*) として呼べる関数オブジェクト
  /// @param box 調べる範囲（ワールド座標の AABB）
  /// @param cb void(Entity*)。重なる「可能性がある」物なので、正確な判定は呼び出し側で行うこと
  /// @details 全エンティティを走査して当たり判定する代わりに使う（弾の当たり判定など）。
  ///          BVH の位置は UpdateEntities / ResolveCollisions の先頭で同期した時点のもの
  ///          （葉は少し太らせてあるので、同じフレーム内の小さな移動では取りこぼさない）。
  ///          非アクティブ・破棄予定・コライダー無効のエンティティは含まれない。
  template <class Callback>
  void QueryColliderCandidates(const Chaso::BoundingBox& box, Callback&& cb) {
      if (broadphase_.IsDirty()) {
          broadphase_.Sync(entities_);
      }
      broadphase_.QueryBox(box, [&](const ColliderBroadphase::Entry& en) {
          // Sync 以降に破棄されたエンティティを触らないよう、生存を確かめてから渡す
          if (std::shared_ptr<Entity> e = en.weak.lock()) {
              cb(e.get());
          }
          return true;
      });
  }

  // ============================================================
  // 当たり判定クエリ（レイキャスト・形状キャスト・範囲検索）
  // ------------------------------------------------------------
  // どれも ColliderComponent を持つアクティブなエンティティが対象（AABB / 球。Capsule は AABB 扱い）。
  // 候補は BVH から引き、最終判定は呼んだ時点の TransformComponent で行う。
  // BVH の同期は UpdateEntities / ResolveCollisions の先頭なので、同じフレーム中に
  // 大きく（0.25m 以上）動いた物を確実に拾いたいときは先に SyncColliderBroadphase() を呼ぶ。
  // そのフレームに CreateEntity したばかりの物（pendingEntities_）は次のフレームから対象になる。
  // ============================================================

  /// @brief レイを飛ばして最も近い当たりを返す
  /// @param origin      起点（ワールド座標）
  /// @param direction   方向（正規化していなくてよい。長さ 0 なら当たらない）
  /// @param maxDistance 最大距離（m）
  /// @param outHit      当たった物の情報（当たらなければ変更しない）
  /// @param filter      絞り込み条件
  /// @return 当たれば true
  /// @note 起点がコライダーの中にある場合は distance = 0、normal = -direction で当たりとする。
  bool Raycast(const Chaso::Vector3& origin, const Chaso::Vector3& direction, float maxDistance,
               RaycastHit& outHit, const QueryFilter& filter = {});

  /// @brief レイを飛ばして最も近い当たりを返す（Chaso::Ray 版。Chaso::ScreenPointToRay と組み合わせてマウスで選ぶときなど）
  /// @param ray         レイ
  /// @param maxDistance 最大距離（m）
  /// @param outHit      当たった物の情報
  /// @param filter      絞り込み条件
  /// @return 当たれば true
  bool Raycast(const Chaso::Ray& ray, float maxDistance, RaycastHit& outHit,
               const QueryFilter& filter = {}) {
      return Raycast(ray.origin, ray.direction, maxDistance, outHit, filter);
  }

  /// @brief レイを飛ばして当たった物をすべて返す（近い順）
  /// @param origin      起点
  /// @param direction   方向
  /// @param maxDistance 最大距離（m）
  /// @param outHits     結果の出力先（clear してから詰める）
  /// @param filter      絞り込み条件
  /// @return 当たった数
  size_t RaycastAll(const Chaso::Vector3& origin, const Chaso::Vector3& direction, float maxDistance,
                    std::vector<RaycastHit>& outHits, const QueryFilter& filter = {});

  /// @brief 球を飛ばして最も近い当たりを返す（太いレイ。接地判定や太い弾に）
  /// @param origin      球の中心の起点
  /// @param radius      球の半径（m）
  /// @param direction   方向
  /// @param maxDistance 球の中心が進む最大距離（m）
  /// @param outHit      当たった物の情報（distance は球の中心が進んだ距離、point は相手の表面上の接点）
  /// @param filter      絞り込み条件
  /// @return 当たれば true
  /// @note 起点の時点で重なっている物は distance = 0 で当たりとする。
  bool SphereCast(const Chaso::Vector3& origin, float radius, const Chaso::Vector3& direction,
                  float maxDistance, RaycastHit& outHit, const QueryFilter& filter = {});

  /// @brief 球と重なっているエンティティを列挙する
  /// @param center 球の中心
  /// @param radius 半径（m）
  /// @param out    結果の出力先（clear してから詰める。entities_ の並び順）
  /// @param filter 絞り込み条件
  /// @return 見つかった数
  size_t OverlapSphere(const Chaso::Vector3& center, float radius, std::vector<Entity*>& out,
                       const QueryFilter& filter = {});

  /// @brief 軸平行な箱と重なっているエンティティを列挙する
  /// @param center      箱の中心
  /// @param halfExtents 箱の半サイズ
  /// @param out         結果の出力先（clear してから詰める。entities_ の並び順）
  /// @param filter      絞り込み条件
  /// @return 見つかった数
  size_t OverlapBox(const Chaso::Vector3& center, const Chaso::Vector3& halfExtents,
                    std::vector<Entity*>& out, const QueryFilter& filter = {});

  /// @brief コライダーの BVH を今の位置に同期し直す
  /// @details 同じフレーム中に大きく動かした直後にクエリを撃つときに呼ぶ（毎回呼ぶ必要はない）。
  ///          pendingEntities_ はマージしない（更新ループ中に entities_ を伸ばすと
  ///          UpdateEntities が握っている要素の参照が無効になるため）。
  void SyncColliderBroadphase() {
      broadphase_.Sync(entities_);
  }

  // ============================================================
  // プレハブ（Resources/Prefabs/*.prefab.json）
  // ------------------------------------------------------------
  // エディタの Hierarchy 右クリック「Save as Prefab」で保存したエンティティ群（子孫込み）を
  // 実行時に何度でも生成する。生成のたびに GUID を振り直すので、同じプレハブを何個置いてもよい。
  // ============================================================

  /// @brief プレハブファイルからエンティティを生成してシーンに追加する
  /// @param path     プレハブのパス（"Prefabs/Bullet" のように拡張子・"Resources/" は省略可）
  /// @param position ルートを置く位置（nullptr ならプレハブ保存時の位置のまま。子も同じだけずらす）
  /// @return 生成したルートエンティティ（読めなければ nullptr）
  /// @details 更新ループ中（スクリプトの OnUpdate など）から呼んでよい。
  ///          生成したエンティティは pendingEntities_ に入り、そのフレームの更新の後でシーンに加わる。
  ///          ファイルは初回だけ読み、以後はキャッシュを使う。
  std::shared_ptr<Entity> InstantiatePrefab(const std::string& path,
                                            const Chaso::Vector3* position = nullptr);

  /// @brief 位置を指定してプレハブを生成する（InstantiatePrefab(path, &position) の省略形）
  /// @param path     プレハブのパス
  /// @param position ルートを置く位置
  /// @return 生成したルートエンティティ（読めなければ nullptr）
  std::shared_ptr<Entity> InstantiatePrefab(const std::string& path, const Chaso::Vector3& position) {
      return InstantiatePrefab(path, &position);
  }

  /// @brief プレハブの JSON からエンティティを生成してシーンに追加する
  /// @param prefab   Prefab::Capture() の戻り値と同じ形式の JSON
  /// @param position ルートを置く位置（nullptr なら保存時の位置）
  /// @return 生成したルートエンティティ（形式が不正なら nullptr）
  /// @note 名前を InstantiatePrefab と分けているのは、文字列リテラルが std::string と
  ///       nlohmann::json のどちらにも変換できて呼び出しが曖昧になるため。
  std::shared_ptr<Entity> InstantiatePrefabJson(const nlohmann::json& prefab,
                                                const Chaso::Vector3* position = nullptr);

  /// @brief 動的に生成したエンティティのランタイムリソースを初期化する
  /// @param e 初期化するエンティティ
  /// @details 派生クラスでオーバーライドして、モデルロードやメッシュ生成を行う
  virtual void InitDynamicEntityRuntime(Entity& e) {}

  /// @brief シーンをファイルへ保存する（エディタの Ctrl+S が呼ぶ）
  /// @return 保存できたら true。保存先を持たないシーンは false
  virtual bool Save() { return false; }

  /// @brief 動的に生成したエンティティのランタイムリソースを解放する
  /// @param e 解放するエンティティ
  virtual void ReleaseDynamicEntityRuntime(Entity& e) {}

protected:
  std::vector<std::shared_ptr<Entity>> entities_; ///< シーン内のエンティティ一覧
  std::vector<std::shared_ptr<Entity>> pendingEntities_; ///< 更新ループ中に生成されたエンティティの一時バッファ
  uint32_t selectedEntityId_ = 0; ///< 選択中のエンティティ ID
  std::unique_ptr<GameModeBase> gameMode_ = std::make_unique<GameModeBase>(); ///< ゲームルールの管理
  SceneContext* currentContext_ = nullptr; ///< 現在フレームの SceneContext
  bool showColliderGizmos_ = false; ///< コライダーを全描画するデバッグフラグ
  bool showAllGizmos_ = false; ///< 全デバッグ描画（F4）フラグ

  /// @brief コライダーの粗い判定（DynamicBVH）。ResolveCollisions / TestBlockingOverlap が使う
  /// @details UpdateEntities と ResolveCollisions の先頭で全エンティティと同期する
  ///          （前フレームの ResolveCollisions 以降に、押し出し・アニメーションの読み戻し・
  ///          エディタ操作などで位置が変わっている可能性があるため）。
  ///          同期は 1 体あたりコンポーネント検索 4 回＋箱の比較で、動いていない物は BVH を触らない。
  ColliderBroadphase broadphase_;

  /// @brief アクティブな全エンティティを更新する
  /// @param deltaTime 前フレームからの経過時間（秒）
  /// @details インデックスベースループを使用し、ループ中の entities_ push_back による
  ///          イテレータ無効化を回避する（新規エンティティは pendingEntities_ 経由で追加される）
  void UpdateEntities(float deltaTime) {
    // スクリプトの MoveAndSlide（TestBlockingOverlap）が引く BVH を最新にしておく
    broadphase_.Sync(entities_);
    const size_t count = entities_.size(); // ループ前にサイズを固定
    for (size_t i = 0; i < count; ++i) {
      auto& e = entities_[i];
      if (e && e->IsActive() && !e->IsPendingDestroy()) {
        e->UpdateAll(deltaTime);
      }
    }
    FlushPendingEntities();
  }

  /// @brief エンティティ同士の衝突を検出し、押し出しとコールバック通知を行う
  void ResolveCollisions();

  /// @brief 破棄マークされたエンティティ（および null）を除去し、後始末する
  void RemoveDeadEntities() {
    // 破棄予定のエンティティを先に別の入れ物へ退避して参照を残しておく。
    // entities_ から消しながら解放すると、スクリプトの OnDestroy から
    // GetEntities() を辿ったときに解放途中の要素を触ってしまう。
    std::vector<std::shared_ptr<Entity>> doomed;
    for (auto& e : entities_) {
      if (!e || e->IsPendingDestroy()) doomed.push_back(e);
    }
    if (doomed.empty()) return;

    broadphase_.MarkDirty();
    entities_.erase(
      std::remove_if(entities_.begin(), entities_.end(),
        [](const std::shared_ptr<Entity>& e) {
          return !e || e->IsPendingDestroy();
        }),
      entities_.end());

    // entities_ が正しい状態になってから後始末する。
    // 順序は OnExit と揃えて「スクリプトへ通知 → ランタイムリソース解放」とする。
    // 先に解放するとスクリプトの OnDestroy から解放済みハンドルを触りうるため。
    for (auto& e : doomed) {
      if (!e) continue;
      if (auto* nsc = e->GetComponent<NativeScriptComponent>()) {
        nsc->DestroyAllScripts();
      }
    }
    // ランタイムリソース（モデル／メッシュ／ライト等のハンドル）は shared_ptr の
    // 破棄では返らないため、ここで明示的に解放する。これを忘れると、撃破した敵や
    // 破棄されたエフェクトのぶんだけハンドルが積み上がり、シーンを抜けるまで回収されない。
    for (auto& e : doomed) {
      if (e) ReleaseDynamicEntityRuntime(*e);
    }
    doomed.clear();
  }

  /// @brief 名前が最初に一致したエンティティに破棄マークを付ける
  /// @param name 破棄するエンティティの名前
  /// @return 見つかって破棄マークを付けたら true
  bool DestroyEntityByName(const std::string& name) {
    for (auto& e : entities_) {
      if (e && e->Name() == name) { e->Destroy(); return true; }
    }
    return false;
  }

  /// @brief ID が一致したエンティティに破棄マークを付ける
  /// @param id 破棄するエンティティの ID
  /// @return 見つかって破棄マークを付けたら true
  bool DestroyEntityById(uint32_t id) {
    for (auto& e : entities_) {
      if (e && e->Id() == id) { e->Destroy(); return true; }
    }
    return false;
  }

public:
  /// @brief 名前でエンティティを検索する
  /// @param name 検索するエンティティの名前
  /// @return 最初に一致したエンティティ。見つからなければ nullptr
  /// @note スクリプト側（ScriptableEntity 派生）から名前でエンティティを引くために
  ///       public にしている。protected のままだと Scene の派生クラス以外から
  ///       呼べず、T-20 のルート分岐がタグ参照先を辿れない。
  Entity* FindEntityByName(const std::string& name) {
    for (auto& e : entities_) {
      if (e && e->Name() == name) return e.get();
    }
    return nullptr;
  }

  /// @brief ID でエンティティを検索する
  /// @param id 検索するエンティティの ID（実行時 ID）
  /// @return 一致したエンティティ。見つからなければ nullptr
  /// @note pendingEntities_ にある未マージのエンティティは対象外
  std::shared_ptr<Entity> FindEntityById(uint32_t id) {
    for (auto& e : entities_) {
      if (e && e->Id() == id) return e;
    }
    return nullptr;
  }

  /// @brief GUID でエンティティを検索する
  /// @param guid 検索するエンティティの GUID（保存データ上の永続 ID）
  /// @return 一致したエンティティ。見つからなければ nullptr
  /// @note pendingEntities_ にある未マージのエンティティは対象外
  std::shared_ptr<Entity> FindEntityByGuid(uint64_t guid) {
    for (auto& e : entities_) {
      if (e && e->Guid() == guid) return e;
    }
    return nullptr;
  }

  /// @brief エンティティとその子孫すべてに再帰的に破棄マークを付ける
  /// @param entity 破棄するエンティティ（nullptr なら何もしない）
  /// @note 子は ParentGuid が entity の GUID と一致するものを entities_ から探す
  void DestroyEntityRecursive(const std::shared_ptr<Entity>& entity) {
    if (!entity) return;
    entity->Destroy();
    for (auto& child : entities_) {
      if (child && child->ParentGuid() == entity->Guid()) {
        DestroyEntityRecursive(child);
      }
    }
  }
};

} // namespace Chaso
