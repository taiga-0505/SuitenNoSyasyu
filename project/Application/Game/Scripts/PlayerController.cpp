#include "ECS/ScriptableEntity.h"
#include "ECS/ScriptRegistry.h"
#include "ECS/TransformComponent.h"
#include "ECS/ColliderComponent.h"
#include "ECS/NativeScriptComponent.h"
#include "ECS/PrimitiveMeshComponent.h"
#include "Input/Input.h"
#include "Game/Framework/GameInput.h"
#include "Common/EngineConfig.h"
#include "RenderCommon.h"
#include "Render/Systems/RenderInteractiveWater.h"
#include "Scene.h"
#include "Game/Framework/StateMachine.h"
#include "Game/Framework/TuningTable.h"
#include <array>
#include <iostream>
#include <cmath>
#include <cstdlib>

#include "Game/Framework/WaterRipple.h"
#if RC_ENABLE_IMGUI
#include "imgui/imgui.h"
#endif

/// @brief プレイヤーの移動・被ダメージ・HUD 表示を担うスクリプト
/// @details 水面上を移動して波を立て、タグ経由で受け取ったダメージ／スコアを反映する。
///          HP が 0 になると落下・着水し、シーン側へ "game_over" タグで通知する。
///
///          生存中 / 死亡後で毎フレームの処理がまるごと違うため、以前の `isDead` フラグと
///          `if (isDead) { ...; return; }` の分岐を State パターン（AliveState / DeadState）に分けた。
///          死亡への遷移は「生存中の状態」自身が被ダメージの結果を見て決める。
class PlayerController : public Chaso::ScriptableEntity {
public:
    /// @brief HP の調整 UI とスコア表示、調整値の表を ImGui に出す
    void OnImGui() override {
#if RC_ENABLE_IMGUI
        ImGui::DragInt("HP##PC", &hp, 1, 0, maxHp);
        ImGui::Text("Score: %d", score);
#endif
        TuningTable::Draw(TuningFields_(), "PlayerController");
    }

protected:
    /// @brief 基底の項目に、調整値の表を足して JSON へ書き出す
    /// @return 書き出した json
    nlohmann::json Serialize() override {
        nlohmann::json j = Chaso::ScriptableEntity::Serialize();
        TuningTable::Save(j, TuningFields_());
        return j;
    }

    /// @brief 基底の項目と調整値の表を JSON から読み込む
    /// @param j 読み込み元
    void Deserialize(const nlohmann::json& j) override {
        Chaso::ScriptableEntity::Deserialize(j);
        TuningTable::Load(j, TuningFields_());
    }

    /// @brief 生成時にログを出力し、生存中の状態から始める
    void OnCreate() override;

    /// @brief 現在の状態（生存中 / 死亡後）の処理を 1 フレーム進める
    /// @param deltaTime 前フレームからの経過時間（秒）
    void OnUpdate(float deltaTime) override;

    /// @brief HUD（HP バー・スコア・死亡オーバーレイ）を描画する
    void OnRender() override {
        DrawHUD();
    }

    /// @brief 破棄時にログを出力する
    void OnDestroy() override {
        std::cout << "[PlayerController] OnDestroy\n";
    }

private:
    class AliveState; ///< 生存中：落下・着水、被ダメージ、入力による移動
    class DeadState;  ///< 死亡後：重力で落ちて着水するだけ

    // --- HUD の配置・色（調整値ではない固定の見た目） ---
    static constexpr float kHpBarX = 20.0f;            ///< HP バーの左端（画面左からの px）
    static constexpr float kHpBarBottomOffset = 50.0f; ///< HP バーの上端（画面下端から上への px）
    static constexpr float kHpBarWidth = 200.0f;       ///< HP バーの幅（px）
    static constexpr float kHpBarHeight = 20.0f;       ///< HP バーの高さ（px）
    static constexpr Chaso::Vector4 kHpBarBgColor = {0.3f, 0.05f, 0.05f, 0.8f}; ///< HP バーの背景色（暗い赤）
    static constexpr Chaso::Vector4 kHpBarFrameColor = {1.0f, 1.0f, 1.0f, 0.5f}; ///< HP バーの枠線の色
    static constexpr float kHpColorBlue = 0.1f;        ///< 残り HP の色の青成分
    static constexpr float kHpColorAlpha = 0.9f;       ///< 残り HP の色の不透明度
    static constexpr float kScoreRightOffset = 220.0f; ///< スコアの丸の並びの左端（画面右端から左への px）
    static constexpr float kScoreY = 30.0f;            ///< スコアの丸の 1 段目の Y（px）
    static constexpr int kScoreMaxDots = 20;           ///< スコアの丸を描く最大個数
    static constexpr int kScoreDotsPerRow = 10;        ///< スコアの丸を 1 段に並べる個数（これで折り返す）
    static constexpr float kScoreDotSpacing = 20.0f;   ///< スコアの丸の間隔（縦横共通, px）
    static constexpr float kScoreDotRadius = 7.0f;     ///< スコアの丸の半径（px）
    static constexpr Chaso::Vector4 kScoreDotColor = {0.3f, 0.7f, 1.0f, 0.9f}; ///< スコアの丸の色
    static constexpr float kGameOverBandTop = 0.4f;    ///< ゲームオーバーの赤帯の上端（画面高さに対する割合）
    static constexpr float kGameOverBandBottom = 0.6f; ///< ゲームオーバーの赤帯の下端（画面高さに対する割合）
    static constexpr Chaso::Vector4 kGameOverBandColor = {0.8f, 0.1f, 0.1f, 0.7f}; ///< ゲームオーバーの赤帯の色

    /// @struct Params
    /// @brief 調整値（シーン JSON に保存し、Inspector で調整する）
    struct Params {
        float speed = 5.0f;              ///< 移動速度（m/s）
        float invincibleDuration = 1.0f; ///< 被弾後の無敵時間（秒）
        float weight = 5.0f;             ///< 着水のしぶきの大きさに効く重さ
        float gravity = 9.8f;            ///< 落下の重力加速度
        float splashHeight = 0.1f;       ///< この高さより上から水面へ落ちたら水しぶきを出す
        float areaLimit = 45.0f;         ///< プレイエリアの半幅（X / Z とも ±この値に制限, m）
        float wakeStrength = 0.03f;      ///< 航跡の強さ（速さに掛ける係数）
        float wakeRadius = 0.03f;        ///< 航跡の半径（水面 UV）
    };
    Params p_; ///< 調整値

    /// @brief 調整値の表（保存・読み込み・Inspector で共通に使う）
    /// @return 表
    std::array<TuningTable::Field, 8> TuningFields_() {
        return {{
            {"speed", &p_.speed, 0.1f, 0.1f, 50.0f, "移動速度（m/s）"},
            {"invincibleDuration", &p_.invincibleDuration, 0.05f, 0.0f, 10.0f, "被弾後の無敵時間（秒）"},
            {"weight", &p_.weight, 0.1f, 0.1f, 50.0f, "着水しぶきの重さ"},
            {"gravity", &p_.gravity, 0.1f, 0.0f, 50.0f, nullptr},
            {"splashHeight", &p_.splashHeight, 0.01f, 0.0f, 2.0f, nullptr},
            {"areaLimit", &p_.areaLimit, 0.5f, 1.0f, 200.0f, "プレイエリアの半幅（m）"},
            {"wakeStrength", &p_.wakeStrength, 0.001f, 0.0f, 0.2f, nullptr},
            {"wakeRadius", &p_.wakeRadius, 0.001f, 0.0f, 0.2f, nullptr},
        }};
    }

    int hp = 5;                      ///< 現在の HP
    int maxHp = 5;                   ///< 最大 HP
    float invincibleTimer = 0.0f;    ///< 被弾後の無敵の残り時間（秒）
    int score = 0;                   ///< スコア

    Chaso::Vector3 prevPosition_ = {0.0f, 0.0f, 0.0f};
    bool firstUpdate_ = true;
    float verticalVel_ = 0.0f;
    StateMachine<PlayerController> fsm_; ///< 生存中 / 死亡後の状態

    /// @brief 死亡しているか
    /// @return 死亡後の状態なら true
    bool IsDead() const;

    /// @brief 死亡後の処理：重力で落下し、空中から水面に落ちた時だけ水しぶきを上げる
    /// @param deltaTime 前フレームからの経過時間（秒）
    void UpdateSinking(float deltaTime) {
        auto* tr = GetComponent<Chaso::TransformComponent>();
        if (!tr) return;
        float prevY = tr->position.y;

        verticalVel_ -= p_.gravity * deltaTime;
        tr->position.y += verticalVel_ * deltaTime;
        // 空中から水面に落ちた時だけ水しぶきを上げる
        if (prevY > p_.splashHeight && tr->position.y <= p_.splashHeight) {
            float impactSpeed = std::abs(verticalVel_);
            WaterRipple::SpawnLandingSplash({tr->position.x, 0.0f, tr->position.z}, impactSpeed, p_.weight);
        }
    }

    /// @brief 生存中の落下・着水：空中にいれば落下し、水面に着いたら止める
    /// @param deltaTime 前フレームからの経過時間（秒）
    void UpdateFloating(float deltaTime) {
        auto* tr = GetComponent<Chaso::TransformComponent>();
        if (!tr) return;
        float prevY = tr->position.y;

        // 生きている時も空中にいれば落下する
        if (tr->position.y > 0.0f) {
            verticalVel_ -= p_.gravity * deltaTime;
            tr->position.y += verticalVel_ * deltaTime;

            // 水面に着水
            if (tr->position.y <= 0.0f) {
                tr->position.y = 0.0f;
                if (prevY > p_.splashHeight) {
                    float impactSpeed = std::abs(verticalVel_);
                    WaterRipple::SpawnLandingSplash({tr->position.x, 0.0f, tr->position.z}, impactSpeed, p_.weight);
                }
                verticalVel_ = 0.0f;
            }
        } else {
            tr->position.y = 0.0f;
            verticalVel_ = 0.0f;
        }
    }

    /// @brief 他スクリプトがタグで積んだダメージを取り出して反映し、タグを消す
    /// @return このダメージで死亡したら true
    bool ConsumePendingDamage() {
        Chaso::Entity* self = GetEntity();
        if (!self) return false;
        int dmg = self->GetTagInt("pending_damage", 0);
        if (dmg > 0) {
            self->ClearTag("pending_damage");
            return TakeDamage(dmg);
        }
        return false;
    }

    /// @brief 他スクリプトがタグで積んだスコア加算を取り出して反映し、タグを消す
    void ConsumePendingScore() {
        Chaso::Entity* self = GetEntity();
        if (!self) return;
        int scoreAdd = self->GetTagInt("score_add", 0);
        if (scoreAdd > 0) {
            self->ClearTag("score_add");
            score += scoreAdd;
        }
    }

    /// @brief 無敵時間の減算、入力による移動、水面への波生成を行う
    /// @param deltaTime 前フレームからの経過時間（秒）
    void UpdateMovement(float deltaTime) {
        auto* tr = GetComponent<Chaso::TransformComponent>();
        if (!tr) return;

        Chaso::Input* input = Chaso::Input::GetInstance();
        if (!input) return;

        // === 無敵時間の減算 ===
        if (invincibleTimer > 0.0f) {
            invincibleTimer -= deltaTime;
        }

        // === 移動 ===
        float moveX = 0.0f;
        float moveZ = 0.0f;

        // 入力アクション（MoveX / MoveY。WASD / 矢印キー / 左スティック / 十字キー）。
        // スティックのデッドゾーンと -1〜1 への丸めは InputActions が行う
        moveX += GameInput::Actions().GetValue(GameInput::kMoveX);
        moveZ += GameInput::Actions().GetValue(GameInput::kMoveY);

        // キーボードとパッドの同時入力で 1 を超えないよう各軸をクランプしてから移動
        if (moveX >  1.0f) moveX =  1.0f;
        if (moveX < -1.0f) moveX = -1.0f;
        if (moveZ >  1.0f) moveZ =  1.0f;
        if (moveZ < -1.0f) moveZ = -1.0f;

        tr->position.x += moveX * p_.speed * deltaTime;
        tr->position.z += moveZ * p_.speed * deltaTime;

        // プレイエリア（±areaLimit。既定 45）内に位置を制限する
        const float areaLimit = p_.areaLimit;
        if (tr->position.x > areaLimit)  tr->position.x = areaLimit;
        if (tr->position.x < -areaLimit) tr->position.x = -areaLimit;
        if (tr->position.z > areaLimit)  tr->position.z = areaLimit;
        if (tr->position.z < -areaLimit) tr->position.z = -areaLimit;

        // 移動中は水面に波を立てる
        // ワールド座標 (-50〜50) を水面 UV (0〜1) に変換し、前フレーム位置に負・現在位置に正の波源を置いて航跡を表現する
        if (moveX != 0.0f || moveZ != 0.0f) {
            float velocity = std::sqrt(moveX * moveX + moveZ * moveZ) * p_.speed;

            // 初回フレームは前フレーム位置が無効なので負の波源を置かない
            WaterRipple::AddWake(prevPosition_, tr->position, velocity * p_.wakeStrength, p_.wakeRadius, !firstUpdate_);
        }

        prevPosition_ = tr->position;
        firstUpdate_ = false;
    }

    /// @brief ダメージを受けて HP を減らし、無敵時間を開始する
    /// @param damage 減らす HP 量
    /// @return このダメージで HP が 0 以下になった（死亡した）なら true
    /// @note 無敵時間中または死亡済みなら何もしない。死亡の遷移と "game_over" タグは呼び出し側の状態が行う
    bool TakeDamage(int damage) {
        if (invincibleTimer > 0.0f || IsDead()) return false;
        hp -= damage;
        invincibleTimer = p_.invincibleDuration;
        if (hp <= 0) {
            hp = 0;
            return true;
        }
        return false;
    }

    /// @brief 死亡したことをシーン側へ "game_over" タグで通知する
    void NotifyGameOver() {
        if (Chaso::Entity* self = GetEntity()) {
            self->SetTag("game_over", 1);
        }
    }

    /// @brief 画面左下に HP バー、右上にスコア（丸の個数）、死亡時は中央に赤帯を描画する
    void DrawHUD() {
        Chaso::SceneContext* ctx = GetSceneContext();
        if (!ctx) return;

        float screenW = static_cast<float>(ctx->app->width);
        float screenH = static_cast<float>(ctx->app->height);

        // === HP バー（画面左下） ===
        float barX = kHpBarX;
        float barY = screenH - kHpBarBottomOffset;
        float barW = kHpBarWidth;
        float barH = kHpBarHeight;

        // 背景（暗い赤）
        Chaso::DrawBox({ barX, barY }, { barX + barW, barY + barH },
                    kHpBarBgColor);

        // 残り HP（HP 割合で緑→赤に変化し、幅も割合に比例）
        float hpRatio = static_cast<float>(hp) / static_cast<float>(maxHp);
        Chaso::Vector4 hpColor = { 1.0f - hpRatio, hpRatio, kHpColorBlue, kHpColorAlpha };
        Chaso::DrawBox({ barX, barY }, { barX + barW * hpRatio, barY + barH }, hpColor);

        // 枠線
        Chaso::DrawBox({ barX, barY }, { barX + barW, barY + barH },
                    kHpBarFrameColor, Chaso::kWire);

        // === スコア表示（画面右上に丸を並べる。kScoreDotsPerRow 個で折り返し、最大 kScoreMaxDots 個まで） ===
        float scoreX = screenW - kScoreRightOffset;
        float scoreY = kScoreY;
        for (int i = 0; i < score && i < kScoreMaxDots; ++i) {
            float cx = scoreX + (i % kScoreDotsPerRow) * kScoreDotSpacing;
            float cy = scoreY + (i / kScoreDotsPerRow) * kScoreDotSpacing;
            Chaso::DrawCircle({ cx, cy }, kScoreDotRadius, kScoreDotColor);
        }

        // === ゲームオーバー時のオーバーレイ（画面中央の赤帯） ===
        if (IsDead()) {
            Chaso::DrawBox({ 0.0f, screenH * kGameOverBandTop }, { screenW, screenH * kGameOverBandBottom },
                        kGameOverBandColor);
        }
    }

};

// ============================================================================
// 状態クラス（PlayerController の private な入れ子クラス）
// ============================================================================

/// @brief 生存中：落下・着水、タグ経由のダメージ／スコア反映、入力による移動
/// @details 被ダメージで HP が尽きたら、自分で死亡状態への遷移を予約する。
///          遷移はこのフレームの処理を最後まで終えてから行われる（以前の実装と同じく、
///          死亡したフレームでも移動・波の処理までは行う）。
class PlayerController::AliveState final : public IState<PlayerController> {
public:
    /// @brief 生存中の 1 フレームぶんの処理
    /// @param owner プレイヤー
    /// @param machine ステートマシン（死亡時の遷移の予約に使う）
    /// @param deltaTime 前フレームからの経過時間（秒）
    void OnUpdate(PlayerController& owner, StateMachine<PlayerController>& machine, float deltaTime) override;

    /// @brief 状態名
    /// @return "Alive"
    const char* Name() const override { return "Alive"; }
};

/// @brief 死亡後：入力や被ダメージ処理は行わず、重力で落下させるだけ
class PlayerController::DeadState final : public IState<PlayerController> {
public:
    /// @brief 死亡した瞬間にシーン側へ "game_over" タグで通知する
    /// @param owner プレイヤー
    /// @param machine ステートマシン（未使用）
    void OnEnter(PlayerController& owner, StateMachine<PlayerController>& machine) override {
        (void)machine;
        owner.NotifyGameOver();
    }

    /// @brief 重力で落下し、空中から水面に落ちた時だけ水しぶきを上げる
    /// @param owner プレイヤー
    /// @param machine ステートマシン（死亡後はどこへも遷移しない）
    /// @param deltaTime 前フレームからの経過時間（秒）
    void OnUpdate(PlayerController& owner, StateMachine<PlayerController>& machine, float deltaTime) override {
        (void)machine;
        owner.UpdateSinking(deltaTime);
    }

    /// @brief 状態名
    /// @return "Dead"
    const char* Name() const override { return "Dead"; }
};

void PlayerController::AliveState::OnUpdate(PlayerController& owner, StateMachine<PlayerController>& machine,
                                            float deltaTime) {
    owner.UpdateFloating(deltaTime);
    // 他スクリプトがタグで積んだダメージ／スコア加算を取り出して反映する
    if (owner.ConsumePendingDamage()) {
        machine.ChangeState<DeadState>();
    }
    owner.ConsumePendingScore();
    owner.UpdateMovement(deltaTime);
}

bool PlayerController::IsDead() const {
    return fsm_.IsIn<DeadState>();
}

void PlayerController::OnCreate() {
    std::cout << "[PlayerController] OnCreate\n";
    fsm_.ChangeState<AliveState>();
    fsm_.ApplyPending(*this);
}

void PlayerController::OnUpdate(float deltaTime) {
    auto* tr = GetComponent<Chaso::TransformComponent>();
    if (!tr) return;
    // OnCreate より先に Update が来ても生存中から始める
    if (!fsm_.HasState()) {
        fsm_.ChangeState<AliveState>();
    }
    fsm_.Update(*this, deltaTime);
}

REGISTER_SCRIPT(PlayerController)
