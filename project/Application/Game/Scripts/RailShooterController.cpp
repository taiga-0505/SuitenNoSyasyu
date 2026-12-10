#include "ECS/ScriptableEntity.h"
#include "ECS/ScriptRegistry.h"
#include "Input/Input.h"
#include "Engine/Input/Controller/Controller.h"
#include "RenderCommon.h"
#include "Engine/Render/RenderContext.h"
#include "Render/Systems/RenderInteractiveWater.h"
#include "Common/Math/MathUtils.h"
#include "Framework/App.h"
#include "Common/GameTime.h"
#include "Common/Log/Log.h"

#if RC_ENABLE_IMGUI
#include "imgui/imgui.h"
#endif

#include "Engine/Camera/CameraMath.h"
#include "Engine/Camera/CameraController.h"
#include "Engine/Graphics/PostProcess/PostProcess.h"
#include "ECS/TransformComponent.h"
#include "ECS/NativeScriptComponent.h"
#include "ECS/CameraComponent.h"
#include "ECS/PrimitiveMeshComponent.h"
#include "ECS/ColliderComponent.h"
#include "ECS/WaterComponent.h"
#include "ECS/LightComponent.h"
#include "Scene.h"
#include "Game/Framework/GameInput.h"
#include "Game/Framework/GameSession.h"
#include "Game/Framework/GameSettings.h"
#include "Game/Framework/StageProgress.h"
#include "Game/Framework/UnderwaterLook.h"
#include "Game/Framework/InkScreenFx.h"
#include "Game/Framework/ExposureFlash.h"
#include "Game/Framework/EntityPool.h"
#include "Game/Framework/StateMachine.h"
#include "Game/Framework/PlayerActions.h"
#include "Game/Framework/PlayerHud.h"
#include "Game/Framework/TagCodec.h"
#include "Game/Framework/TuningTable.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <memory>
#include <utility>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

namespace {
    constexpr float kMinRayLength = 0.0001f; ///< これより短い線分は遮蔽を調べない（長さ 0 のレイを避ける）

    // WaterBullet に渡す弾種（bullet_type タグの値。WaterBullet の BulletKind と同じ並び）
    constexpr int kBulletTypeNormal = 0; ///< 通常弾
    constexpr int kBulletTypeSpread = 1; ///< 拡散弾
    constexpr int kBulletTypeHeavy = 2;  ///< 重い弾

    /// @brief start→end の線分が地形（is_terrain タグ付きのコライダー）に遮られるか判定する
    /// @details 以前は全エンティティを回して AABB を自前で組み立て、スラブ法で判定していた（AABB 以外の形は素通り）。
    ///          今はエンジンの Scene::RaycastAll（BVH で候補を絞る）に任せ、当たった物のうち地形があるかだけを見る。
    ///          地形以外のコライダーも既定ではすべてのレイヤーに属しているため、レイヤーではなくタグで絞っている。
    /// @param scene 地形を探すシーン
    /// @param start 線分の始点
    /// @param end 線分の終点
    /// @return いずれかの地形と交差していれば true（scene が nullptr なら false）
    bool RaycastTerrain(Chaso::Scene* scene, const Chaso::Vector3& start, const Chaso::Vector3& end) {
        if (!scene) return false;
        const Chaso::Vector3 dir = { end.x - start.x, end.y - start.y, end.z - start.z };
        const float length = std::sqrt(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
        if (length <= kMinRayLength) return false;

        Chaso::QueryFilter filter;
        filter.includeTriggers = true; // 以前と同じく、地形ならトリガーでも遮るものとして扱う
        std::vector<Chaso::RaycastHit> hits;
        scene->RaycastAll(start, dir, length, hits, filter);
        for (const auto& hit : hits) {
            if (hit.entity && hit.entity->GetTagInt("is_terrain", 0) == 1) return true;
        }
        return false;
    }

    // ------------------------------------------------------------------------
    // 武器（Strategy パターン）
    // ------------------------------------------------------------------------

    /// @brief 自機の武器の基底クラス（Strategy）
    /// @details 以前は `enum class WeaponType { Normal, Spread, Heavy }` を持ち、
    ///          連射間隔・発射数・狙いの散らし・弾の大きさ・bullet_type タグ・HUD の色を
    ///          それぞれ if / 三項演算子で分岐していた。武器を 1 つ足すと 6 か所以上を
    ///          直す必要があったため、「武器 1 つ = クラス 1 つ」に分け、撃つ側（RailShooterController）は
    ///          今持っている武器に問い合わせるだけにした。
    ///          ダメージ・重力・初速の既定値は弾側（WaterBullet の BulletKind）が bullet_type から決める。
    class IWeapon {
    public:
        virtual ~IWeapon() = default;

        /// @brief WaterBullet に渡す弾種（bullet_type タグの値）
        /// @return 0:通常 / 1:拡散 / 2:重い弾
        virtual int BulletTypeTag() const = 0;

        /// @brief 1 回の射撃で出す弾の数
        /// @return 弾の数
        virtual int ShotCount() const { return 1; }

        /// @brief shotIndex 発目が狙うスクリーン座標
        /// @param center レティクルの位置（画面中央）
        /// @param shotIndex 何発目か（0 始まり）
        /// @return 狙うスクリーン座標
        virtual Chaso::Vector2 AimPoint(const Chaso::Vector2& center, int shotIndex) const {
            (void)shotIndex;
            return center;
        }

        /// @brief 弾の見た目の大きさ（Transform の scale）
        /// @return 一辺の scale
        virtual float BulletScale() const = 0;

        /// @brief 次に撃てるまでの間隔
        /// @param baseCooldown 基準の連射間隔（秒）
        /// @return この武器の連射間隔（秒）
        virtual float Cooldown(float baseCooldown) const { return baseCooldown; }

        /// @brief HUD（左下の武器表示）のマスの色
        /// @param alpha 不透明度（選択中は濃く、それ以外は薄く）
        /// @return マスの色
        virtual Chaso::Vector4 HudColor(float alpha) const = 0;
    };

    /// @brief 通常弾：1 発ずつ、標準の大きさ
    class NormalWeapon final : public IWeapon {
    public:
        int BulletTypeTag() const override { return kBulletTypeNormal; }
        float BulletScale() const override { return kBulletScale; }
        Chaso::Vector4 HudColor(float alpha) const override { return {kHudRgb.x, kHudRgb.y, kHudRgb.z, alpha}; }

    private:
        static constexpr float kBulletScale = 0.3f;                    ///< 弾の大きさ（標準）
        static constexpr Chaso::Vector3 kHudRgb = {0.2f, 0.6f, 1.0f}; ///< HUD のマスの色（青）
    };

    /// @brief 拡散弾：小さな弾を左右に 80 ピクセルずつ散らして 3 発
    class SpreadWeapon final : public IWeapon {
    public:
        int BulletTypeTag() const override { return kBulletTypeSpread; }
        int ShotCount() const override { return kShotCount; }
        Chaso::Vector2 AimPoint(const Chaso::Vector2& center, int shotIndex) const override {
            Chaso::Vector2 target = center;
            target.x += (shotIndex - 1) * kSpreadPx; // -80, 0, 80 ピクセルずらす
            return target;
        }
        float BulletScale() const override { return kBulletScale; }
        Chaso::Vector4 HudColor(float alpha) const override { return {kHudRgb.x, kHudRgb.y, kHudRgb.z, alpha}; }

    private:
        static constexpr int kShotCount = 3;                           ///< 1 回の射撃で出す弾の数
        static constexpr float kSpreadPx = 80.0f;                      ///< 隣の弾との狙いのずれ（ピクセル）
        static constexpr float kBulletScale = 0.2f;                    ///< 弾の大きさ（小さめ）
        static constexpr Chaso::Vector3 kHudRgb = {0.2f, 0.8f, 0.4f}; ///< HUD のマスの色（緑）
    };

    /// @brief 重い弾：大きな弾を 1 発。連射間隔は 2 倍
    class HeavyWeapon final : public IWeapon {
    public:
        int BulletTypeTag() const override { return kBulletTypeHeavy; }
        float BulletScale() const override { return kBulletScale; }
        float Cooldown(float baseCooldown) const override { return baseCooldown * kCooldownScale; }
        Chaso::Vector4 HudColor(float alpha) const override { return {kHudRgb.x, kHudRgb.y, kHudRgb.z, alpha}; }

    private:
        static constexpr float kBulletScale = 0.6f;                    ///< 弾の大きさ（大きめ）
        static constexpr float kCooldownScale = 2.0f;                  ///< 基準の連射間隔に掛ける倍率
        static constexpr Chaso::Vector3 kHudRgb = {0.8f, 0.3f, 0.1f}; ///< HUD のマスの色（橙）
    };

    /// @brief 持っている武器の一覧と、選択中の武器
    /// @details 以前は enum を int にキャストして ±1 し、範囲外を手で 0 / 2 に戻していた。
    ///          循環の規則と「何番目を選んでいるか」をこのクラスに閉じ込め、外からは
    ///          前へ / 次へ / 今の武器 だけを使わせる（カプセル化）。
    class WeaponSelector {
    public:
        /// @brief 通常 → 拡散 → 重い弾 の順で武器を持つ（HUD の並びもこの順）
        WeaponSelector() {
            weapons_.push_back(std::make_unique<NormalWeapon>());
            weapons_.push_back(std::make_unique<SpreadWeapon>());
            weapons_.push_back(std::make_unique<HeavyWeapon>());
        }

        /// @brief 選択中の武器
        /// @return 武器
        const IWeapon& Current() const { return *weapons_[index_]; }

        /// @brief 前の武器へ（先頭からは末尾へ循環）
        void SelectPrevious() { index_ = (index_ + weapons_.size() - 1) % weapons_.size(); }

        /// @brief 次の武器へ（末尾からは先頭へ循環）
        void SelectNext() { index_ = (index_ + 1) % weapons_.size(); }

        /// @brief i 番目の武器を選ぶ（範囲外なら何もしない）
        /// @param i 番号（0 始まり）
        void Select(std::size_t i) {
            if (i < weapons_.size()) index_ = i;
        }

        /// @brief 持っている武器の数
        /// @return 武器の数
        std::size_t Count() const { return weapons_.size(); }

        /// @brief i 番目の武器
        /// @param i 番号（0 始まり）
        /// @return 武器
        const IWeapon& At(std::size_t i) const { return *weapons_[i]; }

        /// @brief i 番目の武器を選んでいるか
        /// @param i 番号（0 始まり）
        /// @return 選択中なら true
        bool IsSelected(std::size_t i) const { return i == index_; }

    private:
        std::vector<std::unique_ptr<IWeapon>> weapons_; ///< 持っている武器（並び順 = 切り替え順）
        std::size_t index_ = 0;                          ///< 選択中の武器の番号
    };
}

/// @brief レールシューティングにおける照準（レティクル）操作を担うスクリプト
/// @details 照準は画面中央に固定し、マウスの移動量（と右スティック）でカメラの向きを変える
///          FPS 型の操作。カメラ（このエンティティの TransformComponent）の rotation は
///          「レールが与える基準の向き ＋ プレイヤーの視点オフセット（yaw / pitch）」で毎フレーム決める。
///          マウスカーソルは Input のカーソルロックで画面中央に固定・非表示にする。
///          ポーズ中（deltaTime = 0 で来るフレーム）はロックを外すので、ポーズメニューを
///          マウスで操作できる。閉じると次のフレームで再びロックする。
///          プレイヤーが変える感度・上下反転は GameSettings（ポーズメニューの設定画面）から読む。
///
///          設計:
///            - 武器は Strategy（IWeapon / WeaponSelector）。
///            - 自機弾は Object Pool（EntityPool）から取り出す。
///            - 水上 / 水中は State パターン（SurfaceState / UnderwaterState）。出入りした瞬間の
///              演出（ラジアルブラー・水滴・露出フラッシュ）を各状態の OnEnter に置く。
///            - 生存（プレイ中 / クリア後）/ 死亡も State パターン（PlayingState / ClearedState / DeadState）。
///              以前は isDead / isGameCleared の 2 つの bool の組み合わせで HUD と操作を分岐していた。
class RailShooterController : public Chaso::ScriptableEntity {
public:
    /// @brief 水中の見た目・墨演出・水面フラッシュ・視点操作の設定と、行動の調整値の表を JSON に書き出す
    /// @return シリアライズした JSON
    nlohmann::json Serialize() override {
        nlohmann::json j = {
            {"underwater", look.ToJson()},
            {"ink", ink.ToJson()},
            {"waterFlash", {
                {"diveEv", diveFlashEv},
                {"diveDuration", diveFlashDuration},
                {"emergeEv", emergeFlashEv},
                {"emergeDuration", emergeFlashDuration},
            }},
            {"look", {
                {"lookSensitivity", lookSensitivity},
                {"controllerLookSpeed", controllerLookSpeed},
                {"deadzone", deadzone},
                {"lockCursor", lockCursor},
                {"maxYawDeg", maxYawDeg},
                {"maxPitchDeg", maxPitchDeg},
            }},
        };
        TuningTable::Save(j, TuningFields_());
        return j;
    }

    /// @brief JSON から水中の見た目・墨演出・水面フラッシュ・視点操作の設定と、行動の調整値の表を読み込む
    /// @param j 読み込む JSON（無いキーは現在値のまま）
    void Deserialize(const nlohmann::json& j) override {
        if (j.contains("underwater")) look.FromJson(j["underwater"]);
        if (j.contains("ink")) ink.FromJson(j["ink"]);
        if (j.contains("waterFlash") && j["waterFlash"].is_object()) {
            const auto& f = j["waterFlash"];
            auto readF = [&](const char* key, float& out) {
                if (f.contains(key) && f[key].is_number()) out = f[key].get<float>();
            };
            readF("diveEv", diveFlashEv);
            readF("diveDuration", diveFlashDuration);
            readF("emergeEv", emergeFlashEv);
            readF("emergeDuration", emergeFlashDuration);
        }
        if (j.contains("look")) {
            const auto& l = j["look"];
            if (l.contains("lookSensitivity"))     lookSensitivity     = l["lookSensitivity"].get<float>();
            if (l.contains("controllerLookSpeed")) controllerLookSpeed = l["controllerLookSpeed"].get<float>();
            if (l.contains("deadzone"))            deadzone            = l["deadzone"].get<float>();
            if (l.contains("lockCursor"))          lockCursor          = l["lockCursor"].get<bool>();
            if (l.contains("maxYawDeg"))           maxYawDeg           = l["maxYawDeg"].get<float>();
            if (l.contains("maxPitchDeg"))         maxPitchDeg         = l["maxPitchDeg"].get<float>();
        }
        TuningTable::Load(j, TuningFields_());
    }

private:
    // --- 状態クラス（定義はクラス定義の後ろ） ---
    class SurfaceState;    ///< 水上
    class UnderwaterState; ///< 水中
    class LifeState;       ///< 生死の状態の基底（被弾・HUD の描き分けを持つ）
    class AliveState;      ///< 生きている状態の共通部分（被弾で HP が減る）
    class PlayingState;    ///< プレイ中
    class ClearedState;    ///< レールの終点に着いた（クリア表示）
    class DeadState;       ///< 力尽きた（GAME OVER）

    /// @brief HUD を 1280x720 基準で描くための配置（PauseMenu と同じレターボックス計算）
    /// @details 振る舞いの無い受け渡し用の値の束なので struct にしている。
    struct HudLayout {
        float s = 1.0f;  ///< 基準解像度 → 実解像度の倍率
        float ox = 0.0f; ///< レターボックス分の X オフセット
        float oy = 0.0f; ///< レターボックス分の Y オフセット
        float fs = 1.0f; ///< フォントの描画倍率（ロード時のスケールとの比）

        static constexpr float kShadowOffset = 2.0f; ///< 影をずらす量（1280x720 基準のピクセル）
        /// @brief 影の色（a は文字の不透明度に掛ける倍率）
        static constexpr Chaso::Vector4 kShadowColor = {0.0f, 0.02f, 0.05f, 0.6f};

        /// @brief 基準座標で指定した位置に、影（2px ずらした暗色）付きで文字を描く
        /// @param font フォント（負なら描かない）
        /// @param text 文字列（空なら描かない）
        /// @param dx 基準座標の X
        /// @param dy 基準座標の Y
        /// @param color 文字の色
        /// @param align 揃え
        void DrawShadowedText(int font, const std::string& text, float dx, float dy,
                              const Chaso::Vector4& color, Chaso::TextAlign align) const {
            if (font < 0 || text.empty()) return;
            const float x = ox + dx * s;
            const float y = oy + dy * s;
            const float sh = kShadowOffset * s;
            Chaso::DrawString(font, text, {x + sh, y + sh},
                              {kShadowColor.x, kShadowColor.y, kShadowColor.z, kShadowColor.w * color.w}, fs, align);
            Chaso::DrawString(font, text, {x, y}, color, fs, align);
        }
    };

    /// @struct Params
    /// @brief 行動の手触りの調整値（シーン JSON のトップレベルに保存し、Inspector の "Action Tuning" で調整する）
    /// @details 八腕ロックオン・弾き返し・大墨・潜航・被弾で、関数の中に直接書いていた値をまとめたもの。
    struct Params {
        // 八腕ロックオン
        float lockMuzzleForward = 0.6f;    ///< 追尾弾を出す位置のカメラ前方オフセット（m）
        float lockMuzzleDown = 0.15f;      ///< 追尾弾を出す位置の下方オフセット（m）
        float lockShotScale = 0.32f;       ///< 追尾弾の大きさ
        float lockRecoilScale = 1.5f;      ///< 一斉発射の反動（recoilMax に掛ける倍率）
        float lockShakeScale = 1.2f;       ///< 一斉発射のカメラシェイク（shakeMax に掛ける倍率）
        float homingLifetime = 4.0f;       ///< 追尾弾（八腕ロックオン・弾き返し）の寿命（秒）
        // 弾き返し
        float deflectShotScale = 0.42f;    ///< 返す墨弾の大きさ
        float deflectHitStop = 0.05f;      ///< 弾き返した瞬間に止める長さ（実時間の秒）
        // 大墨
        float bombMouthForward = 1.2f;     ///< 大玉を吐く位置のカメラ前方オフセット（m）
        float bombMouthDown = 0.45f;       ///< 大玉を吐く位置の下方オフセット（m。照準の少し下）
        float bombShellStartScale = 0.25f; ///< 吐いた直後の大玉の大きさ（画面の真ん中を塞がないよう小さく）
        float bombShellHitRadius = 2.5f;   ///< 敵がこの距離（＋大玉の大きさ）に入ったら弾ける（m）
        float bombRecoilScale = 2.5f;      ///< 吐いた反動（recoilMax に掛ける倍率）
        float bombFireShakeScale = 1.8f;   ///< 吐いたときのカメラシェイク（shakeMax に掛ける倍率）
        float bombHitStop = 0.12f;         ///< 弾けた瞬間に止める長さ（実時間の秒）
        float bombShakeScale = 3.0f;       ///< 弾けたときのカメラシェイク（shakeMax に掛ける倍率）
        // 潜航
        float diveMinAmplitude = 0.5f;     ///< 潜航で下げる量の最小値（m）
        // 被弾
        float damageShakeScale = 2.0f;     ///< 被弾のカメラシェイク（shakeMax に掛ける倍率。射撃時の 2 倍）
        float inkHitShakeScale = 0.6f;     ///< 墨を浴びたときのカメラシェイク（shakeMax に掛ける倍率）
    };
    Params p_; ///< 行動の手触りの調整値

    /// @brief 調整値の表（保存・読み込み・Inspector で共通に使う）
    /// @return 表
    std::array<TuningTable::Field, 19> TuningFields_() {
        return {{
            {"lockMuzzleForward", &p_.lockMuzzleForward, 0.05f, 0.0f, 5.0f, "追尾弾を出す位置の前方オフセット（m）"},
            {"lockMuzzleDown", &p_.lockMuzzleDown, 0.01f, -2.0f, 2.0f, "追尾弾を出す位置の下方オフセット（m）"},
            {"lockShotScale", &p_.lockShotScale, 0.01f, 0.05f, 2.0f, "追尾弾の大きさ"},
            {"lockRecoilScale", &p_.lockRecoilScale, 0.05f, 0.0f, 5.0f, "一斉発射の反動（recoilMax の倍率）"},
            {"lockShakeScale", &p_.lockShakeScale, 0.05f, 0.0f, 5.0f, "一斉発射の揺れ（shakeMax の倍率）"},
            {"homingLifetime", &p_.homingLifetime, 0.1f, 0.5f, 10.0f, "追尾弾の寿命（秒）"},
            {"deflectShotScale", &p_.deflectShotScale, 0.01f, 0.05f, 2.0f, "返す墨弾の大きさ"},
            {"deflectHitStop", &p_.deflectHitStop, 0.01f, 0.0f, 0.5f, "弾き返しのヒットストップ（秒）"},
            {"bombMouthForward", &p_.bombMouthForward, 0.05f, 0.0f, 5.0f, "大玉を吐く位置の前方オフセット（m）"},
            {"bombMouthDown", &p_.bombMouthDown, 0.01f, -2.0f, 2.0f, "大玉を吐く位置の下方オフセット（m）"},
            {"bombShellStartScale", &p_.bombShellStartScale, 0.01f, 0.05f, 2.0f, "吐いた直後の大玉の大きさ"},
            {"bombShellHitRadius", &p_.bombShellHitRadius, 0.1f, 0.0f, 20.0f, "大玉が敵のそばで弾ける距離（m）"},
            {"bombRecoilScale", &p_.bombRecoilScale, 0.05f, 0.0f, 5.0f, "吐いた反動（recoilMax の倍率）"},
            {"bombFireShakeScale", &p_.bombFireShakeScale, 0.05f, 0.0f, 5.0f, "吐いたときの揺れ（shakeMax の倍率）"},
            {"bombHitStop", &p_.bombHitStop, 0.01f, 0.0f, 0.5f, "大墨のヒットストップ（秒）"},
            {"bombShakeScale", &p_.bombShakeScale, 0.05f, 0.0f, 10.0f, "弾けたときの揺れ（shakeMax の倍率）"},
            {"diveMinAmplitude", &p_.diveMinAmplitude, 0.05f, 0.0f, 5.0f, "潜航で下げる量の最小値（m）"},
            {"damageShakeScale", &p_.damageShakeScale, 0.05f, 0.0f, 10.0f, "被弾の揺れ（shakeMax の倍率）"},
            {"inkHitShakeScale", &p_.inkHitShakeScale, 0.05f, 0.0f, 5.0f, "墨を浴びたときの揺れ（shakeMax の倍率）"},
        }};
    }

    // --- 計算・タグの固定値 ---
    static constexpr float kTwoPi = 6.2831853f;          ///< 2π（一周の角度）
    static constexpr float kHalfPi = 1.5707963f;         ///< π/2（真上の向きの角度）
    static constexpr float kDirEpsilon = 1e-4f;          ///< これより短いベクトルは向きが決まらないとみなす
    static constexpr float kMinClipW = 0.1f;             ///< クリップ空間の w がこれ未満ならカメラの後ろとみなす
    static constexpr int kDefaultEnemyHp = 30;           ///< HP タグが未設定の敵に入れる HP
    static constexpr int kInkTagUnit = 100;              ///< pending_ink タグで「墨の強さ 1.0」にあたる値（強さ×100 の整数で積まれる）
    static constexpr int kMinLocksForBonus = 2;          ///< 同時ロックのボーナスが付く最少の数
    static constexpr int kShakeRandSteps = 100;          ///< カメラシェイクの乱数の刻み数
    static constexpr float kShakeRandHalf = 50.0f;       ///< 刻み数の半分（乱数を -1〜1 に直すのに使う）
    static constexpr float kDefaultWaterClarity = 3.0f;  ///< 水の clarity が 0 以下のときの値（Water.PS の屈折と同じ 3m）
    static constexpr uint32_t kHudFontAtlasSize = 1024;  ///< HUD フォントのアトラスの一辺（ピクセル）
    static constexpr float kOutlineColor[4] = {0.04f, 0.08f, 0.16f, 0.85f}; ///< 深度アウトラインの色（RGBA）
    static constexpr float kOutlineThickness = 1.0f;     ///< 深度アウトラインの太さ

    // --- 画面の演出の固定値 ---
    static constexpr float kDropletDiveSpeed = -1.3f;    ///< 着水時のレンズの気泡の速さ（負で上向き）
    static constexpr float kDropletEmergeSpeed = 1.3f;   ///< 出水時のレンズの水滴の速さ（正で下向き）
    static constexpr float kDropletFadeRatio = 0.35f;    ///< 水滴の残り時間がこの割合を切ったら薄めはじめる

    /// @brief スピードブラーの強さ（radialBlurMaxWidth に掛ける倍率。1 で着水と同じ）
    struct BlurStrength {
        static constexpr float kEmerge = 0.7f;    ///< 出水（長さ radialBlurDuration にも掛ける）
        static constexpr float kJust = 1.0f;      ///< 直前回避
        static constexpr float kLockFull = 0.6f;  ///< 八腕ロックオンを 8 本使い切ったとき
        static constexpr float kBombFire = 0.5f;  ///< 大墨を吐いたとき
        static constexpr float kBombBurst = 1.4f; ///< 大墨が弾けたとき
    };

    /// @brief 墨隠れを出したときに足もとの水面へ落とす墨と波紋
    struct CloakWaterFx {
        static constexpr float kInkRadius = 0.05f;     ///< 墨の半径（AddInkSourceAtWorld の radius）
        static constexpr float kInkAmount = 1.6f;      ///< 墨の量（AddInkSourceAtWorld の amount）
        static constexpr float kWaveRadius = 0.03f;    ///< 波紋の半径（AddWaveSourceAtWorld の radius）
        static constexpr float kWaveStrength = -0.3f;  ///< 波紋の強さ（AddWaveSourceAtWorld の strength）
    };

    /// @brief 行動の文字（照準の上に出す）の色
    struct PopupColor {
        static constexpr Chaso::Vector4 kJust = {1.0f, 0.88f, 0.4f, 1.0f};       ///< 見切り（金）
        static constexpr Chaso::Vector4 kLock = {0.85f, 0.55f, 1.0f, 1.0f};      ///< N 連ロック・ロック数（紫）
        static constexpr Chaso::Vector4 kDeflect = {0.6f, 0.9f, 1.0f, 1.0f};     ///< 弾き返し（水色）
        static constexpr Chaso::Vector4 kBomb = {0.85f, 0.75f, 1.0f, 1.0f};      ///< 大墨（薄紫）
        static constexpr Chaso::Vector4 kDiveDodge = {0.55f, 0.85f, 1.0f, 1.0f}; ///< 潜航回避（青）
    };

    /// @brief 大墨の見た目の固定値（粒・煙・水面の墨・画面の暗転）
    struct BombFx {
        // 吐いたとき（口元のしぶき）
        static constexpr int kSprayCount = 10;           ///< 口元から散らす墨の粒の数
        static constexpr float kSprayForward = 3.0f;     ///< 粒を出す位置のカメラ前方オフセット（m。目の前を塞がない距離）
        static constexpr float kSprayDown = 0.3f;        ///< 粒を出す位置の下方オフセット（m）
        static constexpr float kSprayScale = 0.05f;      ///< 粒の大きさ
        static constexpr int kSprayBigEvery = 3;         ///< この個数おきに大きい粒を混ぜる
        static constexpr float kSprayBigScale = 1.6f;    ///< 大きい粒の倍率
        static constexpr float kSprayImpact = 0.5f;      ///< 粒の impactFactor
        // 飛んでいる大玉
        static constexpr float kWobbleFreq = 26.0f;      ///< 脈打つ速さ（rad/秒）
        static constexpr float kWobbleAmp = 0.12f;       ///< 脈打つ幅（大きさに対する割合）
        static constexpr float kGrowTime = 0.12f;        ///< 吐いてから最大の大きさになるまで（秒）
        static constexpr float kTrailInterval = 0.03f;   ///< 墨の尾を出す間隔（秒）
        static constexpr float kTrailMinCamDist = 4.0f;  ///< カメラからこの距離（m）以内の間は尾を出さない
        static constexpr float kTrailCloudScale = 0.35f; ///< 尾の煙の大きさ（大玉の大きさに対する倍率）
        static constexpr Chaso::Vector4 kTrailCloudColor = {0.03f, 0.028f, 0.042f, 0.7f}; ///< 尾の煙の色
        static constexpr float kTrailCloudImpact = 0.8f; ///< 尾の煙の impactFactor
        static constexpr float kTrailDropScale = 0.06f;  ///< 尾からこぼす粒の大きさ
        static constexpr float kTrailDropImpact = 0.25f; ///< 尾からこぼす粒の impactFactor
        // 弾けた所
        static constexpr int kBurstCloudCount = 6;       ///< 弾けた所に出す煙の数（円周上に等間隔）
        static constexpr float kBurstCloudRadius = 1.2f; ///< 煙を並べる円の半径（m）
        static constexpr float kBurstCloudLift = 0.3f;   ///< 1 つおきに煙を持ち上げる高さ（m）
        static constexpr float kBurstCloudScale = 1.4f;  ///< 煙の大きさ
        static constexpr Chaso::Vector4 kBurstCloudColor = {0.03f, 0.028f, 0.042f, 0.85f}; ///< 煙の色
        static constexpr float kBurstCloudImpact = 1.8f; ///< 煙の impactFactor
        static constexpr float kSurfaceMargin = 0.05f;   ///< 水面からこの高さ以内なら水上扱い・粒は水面からこの高さに出す（m）
        static constexpr int kBurstDropCount = 24;       ///< 弾けた所に出す粒の数
        static constexpr float kBurstDropScale = 0.12f;  ///< 粒の大きさの基準
        static constexpr int kBurstDropBigEvery = 5;     ///< この個数おきに大きい粒を混ぜる
        static constexpr float kBurstDropBigScale = 1.8f; ///< 大きい粒の倍率
        static constexpr int kBurstDropSteps = 3;        ///< それ以外の粒の大きさの段数
        static constexpr float kBurstDropStep = 0.25f;   ///< 1 段ごとに足す倍率
        static constexpr float kBurstDropImpact = 1.4f;  ///< 粒の impactFactor
        // 前方の水面一帯
        static constexpr int kSeaSpotCount = 12;         ///< 墨を落とす点の数
        static constexpr int kSeaSpotRows = 4;           ///< 奥行き方向の段の数
        static constexpr float kSeaSpotNear = 12.0f;     ///< いちばん手前の段の距離（m。画面を塞がないよう離す）
        static constexpr float kSeaSpotRowStep = 14.0f;  ///< 段の間隔（m）
        static constexpr float kSeaSpotSideStep = 14.0f; ///< 横の列の間隔（m）
        static constexpr float kSeaSpotJitter = 3.0f;    ///< 1 つおきに左右へずらす量（m）
        static constexpr float kSeaInkRadius = 0.07f;    ///< 墨の半径（AddInkSourceAtWorld の radius）
        static constexpr float kSeaInkAmount = 2.0f;     ///< 墨の量（AddInkSourceAtWorld の amount）
        static constexpr float kSeaWaveRadius = 0.05f;   ///< 波紋の半径（AddWaveSourceAtWorld の radius）
        static constexpr float kSeaWaveStrength = -0.8f; ///< 波紋の強さ（AddWaveSourceAtWorld の strength）
        static constexpr float kSeaCloudLift = 1.2f;     ///< 煙を出す水面からの高さ（m）
        static constexpr float kSeaCloudScale = 1.6f;    ///< 煙の大きさ
        static constexpr Chaso::Vector4 kSeaCloudColor = {0.03f, 0.028f, 0.042f, 0.75f}; ///< 煙の色
        static constexpr float kSeaCloudImpact = 1.5f;   ///< 煙の impactFactor
        // 画面の暗転
        static constexpr float kFlashEv = -1.0f;         ///< 弾けた瞬間の露出（EV）
        static constexpr float kFlashDuration = 0.5f;    ///< 露出が戻るまで（秒）
    };

    /// @brief OnRender で描く HUD の見た目（寸法は画面のピクセル。置き場所は PlayerHud が決める）
    struct HudStyle {
        static constexpr float kFeather = 1.0f;          ///< 円のアンチエイリアス幅（ピクセル）
        static constexpr Chaso::Vector4 kCounterColor = {1.0f, 0.82f, 0.25f, 1.0f}; ///< 反撃中の金色（レティクル・帯・文字）
        static constexpr float kReticleDotHalf = 2.0f;   ///< レティクル中心の点の半分の大きさ
        static constexpr Chaso::Vector4 kReticleDotColor = {0.0f, 0.0f, 0.0f, 1.0f}; ///< レティクル中心の点の色
        static constexpr float kWeaponAlphaSelected = 0.9f; ///< 選択中の武器のマスの不透明度
        static constexpr float kWeaponAlphaIdle = 0.3f;     ///< それ以外の武器のマスの不透明度
        // 墨隠れのゲージ
        static constexpr Chaso::Vector4 kCloakReadyColor = {0.72f, 0.45f, 1.0f, 0.95f}; ///< 使えるとき
        static constexpr Chaso::Vector4 kCloakChargeColor = {0.35f, 0.22f, 0.5f, 0.8f}; ///< 溜まっている途中
        static constexpr Chaso::Vector4 kCloakBackColor = {0.05f, 0.03f, 0.08f, 0.7f};  ///< 背景
        static constexpr Chaso::Vector4 kCloakFrameColor = {1.0f, 1.0f, 1.0f, 0.5f};    ///< 枠
        static constexpr float kCounterBandTop = 5.0f;    ///< 反撃の帯の上端（ゲージの上端から上へ）
        static constexpr float kCounterBandBottom = 2.0f; ///< 反撃の帯の下端（ゲージの上端から上へ）
        static constexpr float kDiveBandTop = 3.0f;       ///< 潜航の帯の上端（ゲージの下端から下へ）
        static constexpr float kDiveBandBottom = 6.0f;    ///< 潜航の帯の下端（ゲージの下端から下へ）
        static constexpr Chaso::Vector4 kDiveReadyColor = {0.45f, 0.85f, 1.0f, 0.9f};  ///< 潜れるとき
        static constexpr Chaso::Vector4 kDiveChargeColor = {0.2f, 0.4f, 0.55f, 0.7f};  ///< 再使用待ち
        // HP ゲージ
        static constexpr float kBlinkRate = 10.0f;        ///< 無敵中の点滅の速さ（1 秒あたりの切り替え回数。0.1 秒ごと）
        static constexpr Chaso::Vector4 kHpBackColor = {0.3f, 0.05f, 0.05f, 0.8f}; ///< 背景（敵の頭上 HP バーも同じ）
        static constexpr float kHpBlue = 0.1f;            ///< 残り HP の色の青成分（赤・緑は HP の割合で決める）
        static constexpr float kHpAlpha = 0.9f;           ///< 残り HP の不透明度
        static constexpr Chaso::Vector4 kHpFrameColor = {1.0f, 1.0f, 1.0f, 0.6f};  ///< 枠
        // 墨ゲージ
        static constexpr float kInkPulseFreq = 8.0f;      ///< 満タン時に脈打つ速さ（rad/秒）
        static constexpr float kInkPulseGreen = 0.2f;     ///< 脈打ちで満タンの色の g に足す最大量
        static constexpr Chaso::Vector4 kInkFullColor = {1.0f, 0.75f, 0.3f, 0.95f};   ///< 満タン（g に脈打ちを足す）
        static constexpr Chaso::Vector4 kInkChargeColor = {0.45f, 0.3f, 0.75f, 0.9f}; ///< 溜まっている途中
        static constexpr Chaso::Vector4 kInkBackColor = {0.05f, 0.03f, 0.08f, 0.75f}; ///< 背景
        static constexpr float kInkFrameAlphaFull = 0.9f; ///< 満タンのときの枠の不透明度
        static constexpr float kInkFrameAlpha = 0.5f;     ///< それ以外の枠の不透明度
        // 八腕ロックオン（寸法は 1280x720 基準のピクセル。描くときに画面の倍率を掛ける）
        static constexpr Chaso::Vector4 kLockColor = {0.85f, 0.45f, 1.0f, 0.9f}; ///< 範囲の輪・マーカーの色
        static constexpr float kLockRangeAlpha = 0.45f;   ///< 範囲の輪の不透明度
        static constexpr float kMarkerShrinkTime = 0.15f; ///< マーカーが絞り込むまで（実時間の秒）
        static constexpr float kMarkerRadius = 16.0f;     ///< 絞り込んだあとのマーカーの半径
        static constexpr float kMarkerExtraRadius = 30.0f; ///< マークした瞬間に足す半径
        static constexpr float kMarkerThickness = 3.0f;   ///< マーカーの輪の太さ
        static constexpr float kMarkerFeather = 1.5f;     ///< マーカーの輪のぼかし（画面のピクセル）
        static constexpr float kMarkerDotRadius = 3.0f;   ///< マーカー中心の点の半径
        // 敵の頭上 HP バー
        static constexpr float kEnemyBarHeadOffset = 1.2f;   ///< 敵の位置からバーを出す高さ（m）
        static constexpr float kEnemyBarScreenMargin = 50.0f; ///< 画面端からこれ以上内側に収める
        static constexpr float kEnemyBarW = 100.0f;          ///< バーの幅
        static constexpr float kEnemyBarH = 10.0f;           ///< バーの高さ
        static constexpr Chaso::Vector4 kEnemyBarFillColor = {0.9f, 0.2f, 0.2f, 0.9f};  ///< 残り HP
        static constexpr Chaso::Vector4 kEnemyBarFrameColor = {1.0f, 1.0f, 1.0f, 0.5f}; ///< 枠
        // 全画面の帯（クリア / GAME OVER）と被弾フラッシュ
        static constexpr float kBandTop = 0.4f;           ///< 帯の上端（画面の高さに対する割合）
        static constexpr float kBandBottom = 0.6f;        ///< 帯の下端（画面の高さに対する割合）
        static constexpr Chaso::Vector4 kClearBandColor = {0.1f, 0.8f, 0.2f, 0.6f}; ///< クリアの帯（緑）
        static constexpr Chaso::Vector4 kDeadBandColor = {0.8f, 0.1f, 0.1f, 0.7f};  ///< GAME OVER の帯（赤）
        static constexpr Chaso::Vector3 kDamageFlashRgb = {1.0f, 0.0f, 0.0f};       ///< 被弾フラッシュの色
        static constexpr float kDamageFlashAlpha = 0.5f;  ///< 被弾フラッシュの最大不透明度
        // 直前回避の輪
        static constexpr float kJustRingStart = 30.0f;    ///< 輪の最初の半径
        static constexpr float kJustRingGrow = 0.6f;      ///< 広がる量（画面の短辺に対する割合）
        static constexpr float kJustRingAlpha = 0.9f;     ///< 輪の最初の不透明度
        static constexpr Chaso::Vector3 kJustRingRgb = {1.0f, 0.85f, 0.35f};  ///< 外側の輪の色（金）
        static constexpr float kJustInnerRatio = 0.8f;    ///< 内側の輪の半径（外側に対する割合）
        static constexpr Chaso::Vector3 kJustInnerRgb = {0.75f, 0.55f, 1.0f}; ///< 内側の輪の色（紫）
        static constexpr float kJustInnerAlpha = 0.7f;    ///< 内側の輪の不透明度（外側に対する倍率）
    };

    /// @brief OnOverlayRender で描く HUD の文字の配置と色（座標は特記なければ 1280x720 基準）
    struct HudText {
        static constexpr float kScoreX = 24.0f;           ///< スコア・反撃表示の左端
        static constexpr float kScoreY = 18.0f;           ///< スコアの上端
        static constexpr float kCounterY = 56.0f;         ///< 反撃中の倍率表示の上端（スコアの下）
        static constexpr Chaso::Vector4 kBaseColor = {1.0f, 1.0f, 1.0f, 1.0f};      ///< スコア・クリアの 2 行目（白）
        static constexpr Chaso::Vector4 kGameOverColor = {1.0f, 0.25f, 0.25f, 1.0f}; ///< GAME OVER（赤）
        static constexpr Chaso::Vector4 kClearTitleColor = {1.0f, 0.97f, 0.85f, 1.0f}; ///< STAGE CLEAR（クリーム）
        static constexpr float kClearLineGap = 6.0f;      ///< クリア表示の 1 行目と 2 行目の隙間
        static constexpr float kPopupOffsetY = 90.0f;     ///< 行動の文字を出す高さ（画面中央から上へ）
        static constexpr float kPopupRise = 20.0f;        ///< 行動の文字が消えるまでに浮かぶ量
        static constexpr float kLockCountOffsetY = 70.0f; ///< ロック数を出す高さ（画面中央から下へ）
        // 大墨のボタン表示（墨ゲージに合わせて画面のピクセルで描く）
        static constexpr float kBombLabelGap = 6.0f;      ///< 墨ゲージとの隙間（画面のピクセル）
        static constexpr float kBombLabelShadow = 1.5f;   ///< 影をずらす量（画面のピクセル）
        static constexpr Chaso::Vector4 kBombLabelColor = {1.0f, 0.85f, 0.4f, 1.0f}; ///< 文字の色（金）
    };

    /// @brief レティクルのスクリーン座標。常に画面中央（毎フレーム解像度から求める）
    Chaso::Vector2 cursorPosition = { 640.0f, 360.0f };

    // 感度調整用パラメータ（プレイヤーが触る倍率・反転は GameSettings 側。ここは基準値）
    float lookSensitivity = 0.0025f;    ///< マウス 1 カウントあたりの回転量（rad）。GameSettings の倍率を掛けて使う
    float controllerLookSpeed = 2.5f;   ///< 右スティックを最大まで倒したときの回転速度（rad/s）。同上
    float deadzone = 0.2f;              ///< アナログスティックのデッドゾーン（20%）
    bool lockCursor = true;             ///< マウスカーソルを画面中央に固定・非表示にする

    // 視点の可動範囲（レールシューターなので真後ろまでは振り向けない）
    float maxYawDeg = 80.0f;    ///< 左右の最大角（度）
    float maxPitchDeg = 60.0f;  ///< 上下の最大角（度）
    float demoAimSharpness = 7.0f; ///< 見せ用デモで照準を目標へ寄せる速さ（1/秒。大きいほど速く合う）

    // 描画設定（仮）
    Chaso::Vector4 reticleColor = { 1.0f, 0.0f, 0.0f, 1.0f };
    float reticleSize = 10.0f;

    // 射撃パラメータ（秒・速さ）
    float fireCooldown = 0.2f;
    float currentCooldown = 0.0f;
    float bulletSpeed = 40.0f;
    float bulletLifetime = 3.0f;

    /// @brief 波紋ハイトマップの窓（一辺 100m）の中心を、カメラの前方へどれだけずらすか（m）
    /// @details 30 なら後ろ 20m・前 80m を覆う。大きくするほど遠くの着弾まで波紋・墨が出るが、
    ///          真横〜斜め後ろの水面が窓から外れやすくなる。
    float waterWindowLookAhead = 30.0f;

    // 演出用パラメータ
    float currentRecoil = 0.0f; // 射撃時のレティクル拡大量
    float recoilMax = 15.0f;    // 射撃時の最大反動量
    float recoilRecoverySpeed = 10.0f; // 反動の戻る速度

    float currentCameraShake = 0.0f; // カメラシェイクの現在強度
    float shakeMax = 0.5f;           // カメラシェイクの最大強度
    float shakeRecoverySpeed = 5.0f; // カメラシェイクの減衰速度

    // プレイヤーステータス（生死は lifeFsm_ の状態で表す）
    int hp = 5;
    int maxHp = 5;
    float invincibleTimer = 0.0f;
    float invincibleDuration = 1.0f;
    float damageHitStop = 0.08f; ///< 被弾の瞬間に止める長さ（実時間の秒）
    float deathHitStop = 0.25f;  ///< 力尽きた瞬間に止める長さ（実時間の秒）
    /// @brief ヒットストップ中の倍率。0 にすると deltaTime = 0 になり、OnUpdate がポーズと区別できなくなる
    static constexpr float kHitStopScale = 0.02f;
    int score = 0;

    // --- 墨隠れ（回避） ---
    // 一人称なのでカメラは動かさず、墨を吐いてその場に隠れる。出している間は被弾も墨も受けない。
    // 出した直後（cloakJustWindow 以内）に攻撃が来ていたら「直前回避」：スローになり、
    // しばらく反撃ボーナス（弾のダメージ増し・連射速度アップ・スコア 2 倍）が付き、再使用待ちも戻る。
    float cloakDuration = 0.45f;       ///< 隠れている（無敵の）長さ（ゲーム時間の秒）
    float cloakJustWindow = 0.15f;     ///< 出してからこの秒数以内に攻撃を受けたら直前回避
    float cloakCooldown = 1.2f;        ///< 出してから次に出せるまで（ゲーム時間の秒）
    float justSlowScale = 0.25f;       ///< 直前回避のスローの倍率
    float justSlowSeconds = 0.9f;      ///< 直前回避のスローの長さ（実時間の秒）
    float justSlowRecover = 0.35f;     ///< スローの終わりの何秒で等速へ戻すか（実時間の秒）
    float counterDuration = 2.5f;      ///< 直前回避のあと反撃ボーナスが続く長さ（実時間の秒）
    int counterDamageBonus = 1;        ///< 反撃中の弾 1 発あたりの追加ダメージ
    float counterFireRateScale = 0.5f; ///< 反撃中の連射間隔の倍率（0.5 で 2 倍速）
    int counterScoreMultiplier = 2;    ///< 反撃中に入るスコアの倍率
    int justScoreBonus = 300;          ///< 直前回避そのもののスコア
    // 墨隠れの見た目（黒いバリア：画面全体に黒紫の膜と六角形の網目。ポストエフェクト InkBarrier）
    float barrierStrength = 0.9f;      ///< バリアの濃さ（ポストエフェクト InkBarrier に渡す倍率）
    bool barrierActive_ = false;       ///< InkBarrier を自分で積んでいるか（外すとき用）

    float cloakTimer_ = 0.0f;          ///< 隠れている残り時間（> 0 の間は無敵）
    float cloakElapsed_ = 0.0f;        ///< 出してからの経過時間（直前回避の判定用）
    float cloakCooldownTimer_ = 0.0f;  ///< 次に出せるまでの残り時間
    bool justThisCloak_ = false;       ///< この墨隠れで直前回避をもう決めたか（1 回の墨隠れで 1 回まで）
    float counterTimer_ = 0.0f;        ///< 反撃ボーナスの残り時間（実時間）
    float barrierReleaseTimer_ = 0.0f; ///< バリアが解けて外へ広がり消えるまでの残り時間（実時間）
    float justFxTimer_ = 0.0f;         ///< 直前回避の演出（輪・文字）の残り時間（実時間）
    static constexpr float kBarrierFormTime = 0.15f;       ///< バリアの網目が中央から画面の外まで広がる時間（ゲーム時間の秒）
    static constexpr float kBarrierReleaseDuration = 0.25f; ///< バリアが解けて消えるまで（実時間の秒）
    static constexpr float kJustFxDuration = 0.8f;  ///< 直前回避の輪・文字が消えるまで（実時間の秒）
    static constexpr float kBarrierFrontFull = 2.0f;      ///< 網目の前線が画面全体に広がりきった値（InkBarrier に渡す）
    static constexpr float kBarrierFrontReach = 1.35f;    ///< 広がる途中の前線の最大値（広がりきったら kBarrierFrontFull にする）
    static constexpr float kBarrierStartStrength = 0.6f;  ///< 張り始めのバリアの濃さ
    static constexpr float kBarrierGrowStrength = 0.4f;   ///< 網目が広がりきるまでに足す濃さ
    static constexpr float kBombBarrierSpreadSpeed = 3.0f; ///< 大墨の膜が広がる速さ（演出の長さの 1/3 で広がりきる）
    int justCount_ = 0;                ///< このステージで直前回避を決めた回数（Inspector 表示用）

    // --- 墨ゲージ（大墨の溜め） ---
    // 直前回避・弾き返し・潜航回避・八腕ロックオンで溜まり、満タンで大墨を撃てる。何もしなくてもゆっくり溜まる。
    // 「避ける・弾く → ゲージ → 大墨」と、行動どうしをつなげるための共通の溜め。
    static constexpr float kInkGaugeMax = 100.0f;
    float inkGauge_ = 0.0f;            ///< 墨ゲージ（0〜kInkGaugeMax）
    float gaugePassiveRate = 1.5f;     ///< 何もしなくても溜まる速さ（/秒）
    float gaugeOnJust = 30.0f;         ///< 直前回避で溜まる量
    float gaugeOnDeflect = 12.0f;      ///< 弾き返し 1 発で溜まる量
    float gaugeOnDiveDodge = 20.0f;    ///< 潜航回避で溜まる量
    float gaugePerLock = 4.0f;         ///< 八腕ロックオンで 1 体マークするごとに溜まる量

    // --- 八腕ロックオン（ホーミング） ---
    // 押している間に照準でなぞった敵を最大 8 体（タコの腕の数）マークし、離すと全員へ追尾する墨弾を撃つ。
    // 弾はタコの腕のように照準のまわりへ放射状に出て、曲がりながら敵へ向かう。
    static constexpr int kMaxLocks = 8;
    /// @brief マークした敵 1 体
    struct LockTarget {
        uint64_t guid = 0;  ///< 敵の GUID
        float age = 0.0f;   ///< マークしてからの秒数（マーカーの絞り込み演出用。実時間）
    };
    std::vector<LockTarget> locks_;    ///< マーク中の敵（マークした順）
    bool lockHeld_ = false;            ///< ロックオンのボタンを押しているか
    float lockRadiusPx = 90.0f;        ///< 照準からこの距離（1280x720 基準のピクセル）に入った敵をマーク
    float lockShotSpeed = 26.0f;       ///< 追尾弾の初速（m/s）
    float lockShotSpread = 0.75f;      ///< 追尾弾を照準のまわりへ広げる強さ（腕の開き）
    int lockShotDamageBonus = 2;       ///< 追尾弾の追加ダメージ（通常弾 1 + これ）
    int lockBonusPerPair = 20;         ///< 同時ロックのボーナス（N 体で N×(N-1)×これ）

    // --- 弾き返し（カウンター） ---
    // 羽根・墨玉・砲弾を撃ち落とすと、撃った敵へ追尾する墨弾を返す（PlayerActions の受け渡しで受け取る）。
    int deflectDamageBonus = 2;        ///< 返す墨弾の追加ダメージ
    float deflectShotSpeed = 34.0f;    ///< 返す墨弾の初速（m/s）
    int deflectScore = 50;             ///< 弾き返し 1 発のスコア
    float deflectSearchRadius = 150.0f; ///< 撃ち手がもういないときに代わりを探す範囲（m）
    std::vector<PlayerActions::Deflect> deflectBuf_; ///< 今フレームに受け取った弾き返し
    int deflectCount_ = 0;             ///< このステージで弾き返した数（Inspector 表示用）

    // --- 大墨（ボム） ---
    // 墨ゲージを使い切り、まわりの敵へダメージ・敵弾を消す・水面一帯を墨で染める。撃った直後は少し無敵。
    int bombDamage = 12;               ///< 敵へのダメージ
    float bombRadius = 90.0f;          ///< 届く範囲（m）
    float bombInvincible = 1.0f;       ///< 撃った直後の無敵（ゲーム時間の秒）
    int bombScorePerHit = 100;         ///< 当てた敵 1 体ごとのスコア
    float bombInvincibleTimer_ = 0.0f; ///< 大墨の無敵の残り
    float bombFxTimer_ = 0.0f;         ///< 大墨の墨が広がる演出の残り（実時間）
    // 大墨の墨の大玉（口から吐いて照準の先へ飛ばし、着弾した所で大墨が弾ける）
    float bombShellSpeed = 38.0f;      ///< 大玉の初速（m/s）
    float bombShellLift = 4.0f;        ///< 大玉を吐くときの上向きの初速（山なりにする。m/s）
    float bombShellGravity = -9.0f;    ///< 大玉の重力（m/s²）
    float bombShellFuse = 0.6f;        ///< 何にも当たらなくてもこの秒数で弾ける
    float bombShellScale = 1.1f;       ///< 大玉の大きさ（吐いた直後は小さく、すぐこの大きさへ）
    bool bombShellFlying_ = false;     ///< 大玉が飛んでいるか
    bool bombShellFromAir_ = true;     ///< 水上から吐いたか（水上なら水面に落ちた所で弾ける）
    float bombShellAge_ = 0.0f;        ///< 吐いてからの秒数
    float bombShellTrailTimer_ = 0.0f; ///< 墨の尾を出す間隔のタイマー
    Chaso::Vector3 bombShellPos_ = { 0.0f, 0.0f, 0.0f }; ///< 大玉の位置
    Chaso::Vector3 bombShellVel_ = { 0.0f, 0.0f, 0.0f }; ///< 大玉の速度
    std::weak_ptr<Chaso::Entity> bombShell_;  ///< 大玉のエンティティ（初回に作り、以降は表示を切り替えて使い回す）
    static constexpr float kBombFxDuration = 0.8f; ///< 大墨の演出の長さ（実時間の秒）

    // --- 潜航（回避） ---
    // 一瞬だけ水面の下へ潜り、上を飛ぶ攻撃をやり過ごす（潜っている間は無敵）。水上にいるときだけ使える。
    // カメラの上下のずらしは "dive_offset_mm" タグで RailMovementScript に渡す（レールの進み方は変えない）。
    float diveDepth = 1.6f;            ///< 水面からどれだけ下まで潜るか（m）
    float diveDownTime = 0.18f;        ///< 潜るまで（ゲーム時間の秒）
    float diveHoldTime = 0.35f;        ///< 潜ったままの時間
    float diveUpTime = 0.3f;           ///< 浮かび上がるまで
    float diveCooldown = 1.8f;         ///< 潜り始めてから次に潜れるまで
    int diveDodgeScore = 150;          ///< 潜航回避（潜っている間に攻撃をやり過ごした）のスコア
    float diveTimer_ = -1.0f;          ///< 潜り始めてからの経過（負なら潜っていない）
    float diveAmplitude_ = 0.0f;       ///< 今回どれだけ下げるか（m。潜り始めの高さから決める）
    float diveCooldownTimer_ = 0.0f;   ///< 次に潜れるまでの残り
    bool diveDodged_ = false;          ///< 今回の潜航で潜航回避をもう決めたか
    static constexpr float kMinDivePhaseTime = 0.01f; ///< 潜る / 浮かぶ時間の下限（0 で割らないため。秒）

    // --- 行動の文字（見切り・弾き返し・N 連ロック・大墨・潜航回避） ---
    std::string popupText_;            ///< 照準の上に出す文字
    Chaso::Vector4 popupColor_ = { 1.0f, 1.0f, 1.0f, 1.0f };
    float popupTimer_ = 0.0f;          ///< 文字の残り時間（実時間）
    static constexpr float kPopupDuration = 0.9f;

    /// @brief 武器（Strategy）。ホイール / LB・RB で切り替える
    WeaponSelector weapons_;

    /// @brief 自機弾の Object Pool
    /// @details 以前はここで「非アクティブな PlayerBullet を集めて再利用し、足りなければ作る」処理を
    ///          直接書いていた（敵弾・砲弾も同じ処理を個別に持っていた）。取り出し規則を EntityPool に
    ///          まとめ、ここは「1 発ぶん取り出す」だけにした。返却は WaterBullet が非アクティブ化で行う。
    EntityPool bulletPool_{"PlayerBullet"};

    // 敵全体（ボス）情報
    int totalEnemyHp = 0;
    int totalEnemyMaxHp = 0;
    bool railFinished_ = false; ///< レールの終点に着いたか（rail_finished タグを見つけたら立つ。PlayingState が見る）

    // 水中の状態（水上 / 水中は waterFsm_ の状態で表す）
    float transitionTimer = 0.0f;
    float transitionSpeed = 2.0f; // 0.5秒で完全に切り替わる

    /// @brief 水面を出入りした瞬間の露出フラッシュ（着水で一瞬暗く、浮上で一瞬白く）
    /// @details 既定値は WaterCameraFx（Title / Select / Result の飛び込み・浮上）と同じ。
    ///          JSON の "waterFlash" キーで上書きできる。EV を 0 にすると出ない。
    float diveFlashEv = ExposureFlashDefaults::kDiveEv;
    float diveFlashDuration = ExposureFlashDefaults::kDiveDuration;
    float emergeFlashEv = ExposureFlashDefaults::kEmergeEv;
    float emergeFlashDuration = ExposureFlashDefaults::kEmergeDuration;
    ExposureFlash waterFlash_;

    /// @brief 水中の見た目（フォグ・光）。深さに応じて浅い色 → 深海色へ変わる。
    /// @details Title の飛び込み・Game 開始時の浮上（DeepRiseIntroScript）と同じ定義。
    ///          JSON の "underwater" キーで上書きできる。
    UnderwaterLook::Params look;

    /// @brief タコの墨で視界が塞がる演出（InkOverlay）。JSON の "ink" キーで上書きできる。
    /// @details 墨玉（InkBlobScript）が自分に `pending_ink` タグを積むので、それを拾って貼る。
    InkScreenFx ink;
    float waterHeight = 0.0f; ///< 水面の高さ（OnCreate でシーンの WaterComponent から拾う）
    Chaso::Vector3 sunDir_ = {-0.5f, -0.8f, 0.5f}; ///< 光の向き（OnCreate でシーンの DirectionalLight から拾う）
    bool hasSunDir_ = false;

    // HUD テキスト（スコア / GAME OVER）。PauseMenu と同じフォント・同じ 1280x720 基準レイアウトで、
    // ゲームのレンダーターゲット内へ描く（ImGui だとエディタのウィンドウ座標に出てしまい、
    // ビューポートの外へはみ出す）。
    static constexpr float kDesignW = 1280.0f;
    static constexpr float kDesignH = 720.0f;
    static constexpr float kScorePx = 30.0f;     ///< スコアの文字サイズ（1280x720 基準）
    static constexpr float kBombLabelScale = 0.55f; ///< 墨ゲージの上の「大墨 Q」の大きさ（スコアの文字に対する倍率）
    static constexpr float kGameOverPx = 72.0f;  ///< GAME OVER の文字サイズ（1280x720 基準）
    std::string hudFontPath = "Resources/fonts/Kiwi_Maru/KiwiMaru-Medium.ttf";
    int scoreFont_ = -1;
    int gameOverFont_ = -1;
    float hudFontScale_ = 1.0f; ///< フォントをロードした時点の実解像度 / 基準解像度

    // 水滴演出（ Screen Droplets ）タイマーと設定
    float dropletTimer = 0.0f;
    float dropletDuration = 3.4f; // 着水・出水時から水滴が残りつづける秒数（水膜が引いて水滴が流れ出るまで）
    float dropletMaxIntensity = 1.0f;
    float dropletSpeed = 1.2f;
    float dropletDistortion = 0.06f;
    float dropletScale = 1.5f;

    // ダイブ時のスピードブラー演出 (RadialBlur) タイマー
    float radialBlurTimer = 0.0f;
    float radialBlurDuration = 0.45f;
    float radialBlurMaxWidth = 0.035f;

    uint64_t bulletsFolderGuid_ = 0;

    // --- 視点操作の状態 ---
    /// @brief レール（シーン）が与えるカメラの基準の向き。視点オフセットはこれに足す
    /// @details 開始演出（DeepRiseIntroScript）が rotation を書き換えるので、演出が終わって
    ///          最初に操作を受け付けるフレームで拾う（演出は終了時に元の向きへ戻す）。
    Chaso::Vector3 baseRotation_ = { 0.0f, 0.0f, 0.0f };
    bool lookInitialized_ = false; ///< baseRotation_ を拾ったか
    float lookYaw_ = 0.0f;         ///< 基準からの左右オフセット（rad）
    float lookPitch_ = 0.0f;       ///< 基準からの上下オフセット（rad。正で下向き）
    /// @brief 前フレームが停止（ポーズ・一時停止）だったか。再開した瞬間の検出用
    bool wasInactive_ = false;
    /// @brief 再開直後、マウスボタンが一度離されるまで射撃を止める
    /// @details ポーズメニューの「つづける」をクリックした指がまだ離れていないフレームで
    ///          弾が出るのを防ぐ。
    bool suppressFireUntilRelease_ = false;

    StateMachine<RailShooterController> waterFsm_; ///< 水上 / 水中
    StateMachine<RailShooterController> lifeFsm_;  ///< プレイ中 / クリア後 / 死亡

    /// @brief マウス入力をゲーム操作として扱ってよいか
    /// @details ロック中はカーソルが Viewport 中央に固定されるので常に true。
    ///          ロックを使わない設定のときは、エディタの Viewport 上にあるときだけ受け付ける
    ///          （インスペクタをドラッグして視点が回るのを防ぐ）。
    /// @param input 入力管理（nullptr なら false）
    /// @return ゲーム操作として扱ってよければ true
    static bool IsMouseForGame(Chaso::Input* input) {
        if (!input) return false;
        if (input->IsCursorLocked()) return true;
#if RC_ENABLE_IMGUI
        return input->IsViewportHovered();
#else
        return true;
#endif
    }

    /// @brief カーソルロックの ON/OFF を今のゲーム状態から決めて Input へ反映する
    /// @param input 反映先の入力管理（nullptr なら何もしない）
    /// @param active 操作を受け付けている（再生中でポーズも一時停止もしていない）か
    void UpdateCursorLock(Chaso::Input* input, bool active) {
        if (!input) return;
        bool want = lockCursor && active;
        // F1 のデバッグカメラ中は右ドラッグで飛び回りたいのでロックしない
        if (Chaso::SceneContext* ctx = GetSceneContext()) {
            if (ctx->camera && ctx->camera->IsUsingDebug()) want = false;
        }
        input->SetCursorLocked(want);
    }

    /// @brief 視点オフセットを基準の向きに足してカメラ（自エンティティ）の rotation に書く
    void ApplyLookToTransform() {
        auto* tr = GetComponent<Chaso::TransformComponent>();
        if (!tr || !lookInitialized_) return;
        tr->rotation = {
            baseRotation_.x + lookPitch_,
            baseRotation_.y + lookYaw_,
            baseRotation_.z
        };
    }

    /// @brief 自機の弾をまとめる "PlayerBullets" フォルダエンティティを取得する（無ければ作成）
    /// @param scene 検索・作成先のシーン
    /// @return フォルダエンティティの GUID（一度見つけたらキャッシュを返す）
    uint64_t GetBulletsFolder(Chaso::Scene* scene) {
        if (bulletsFolderGuid_ != 0) return bulletsFolderGuid_;
        for (auto& e : scene->GetEntities()) {
            if (e->GetName() == "PlayerBullets" && e->IsFolder()) {
                bulletsFolderGuid_ = e->Guid();
                return bulletsFolderGuid_;
            }
        }
        auto folder = scene->CreateEntity("PlayerBullets");
        folder->SetIsFolder(true);
        bulletsFolderGuid_ = folder->Guid();
        return bulletsFolderGuid_;
    }

    // --- 状態まわり（状態クラスが完全型である必要があるので、定義はクラスの後ろ） ---

    /// @brief 水中にいるか
    /// @return 水中の状態なら true
    bool IsUnderwater() const;

    /// @brief 力尽きているか
    /// @return 死亡の状態なら true
    bool IsDead() const;

    /// @brief 水上 / 水中の状態を、出入りの演出なしで設定する
    /// @param startUnderwater 水中から始めるなら true
    void InitWaterState(bool startUnderwater);

    /// @brief 生死の状態が無ければ「プレイ中」から始める
    void EnsureLifeState();

    /// @brief 今の生死の状態に応じた HUD の文字（スコア / クリア / GAME OVER）を描く
    /// @param layout HUD の配置
    void DrawLifeOverlayText(const HudLayout& layout);

    /// @brief 今の生死の状態に応じた全画面の帯（赤 / 緑 / 被弾フラッシュ）を描く
    /// @param screenW 画面の幅（ピクセル）
    /// @param screenH 画面の高さ（ピクセル）
    void DrawLifeScreenBand(float screenW, float screenH);

    /// @brief 自機の位置が水面より下か（水上 / 水中の状態が遷移の判定に使う）
    /// @return 水面より下なら true（Transform が無ければ false）
    bool IsBelowWaterSurface() {
        auto* tr = GetComponent<Chaso::TransformComponent>();
        return tr && tr->position.y < waterHeight;
    }

    /// @brief レンズの水滴・気泡の演出を最大の強さから始める
    /// @param postProcess 演出を積むポストプロセス
    /// @param speed 流れる速さ（正: 下向き＝重力 / 負: 上向き＝気泡）
    /// @param mode 水滴の出方（Dive: 水面ラインが抜けて気泡が昇る / Surface: 水膜が引いて水滴が流れ出る）
    void StartScreenDroplets(Chaso::PostProcess* postProcess, float speed, Chaso::ScreenDropletSim::Mode mode) {
        dropletTimer = dropletDuration;
        dropletSpeed = speed;
        postProcess->SetScreenDropletsIntensity(dropletMaxIntensity);
        postProcess->SetScreenDropletsSpeed(dropletSpeed);
        postProcess->SetScreenDropletsDistortion(dropletDistortion);
        postProcess->SetScreenDropletsScale(dropletScale);
        postProcess->TriggerScreenDroplets(mode);
    }

    /// @brief 水上 → 水中へ入った瞬間の演出（UnderwaterState の OnEnter から呼ぶ）
    void PlayDiveFx() {
        if (Chaso::Entity* self = GetEntity()) {
            self->SetTag("is_underwater", 1);
        }
        Chaso::Log::Print("[Event] Transition to Underwater (Dive)");
        if (auto* postProcess = Chaso::GetRenderContext().GetPostProcess()) {
            // 追加順 = 適用順。Underwater が最後に来るようにする。
            // Underwater は UV を歪めるため、それより後に Caustics や
            // LightShaft を乗せるとジオメトリと模様の位置がズレる。
            // 先に光を乗せてから Underwater でまとめて歪めることで
            // 位置が一致し、かつ模様自体も水で揺らぐようになる。
            // （LightShaft → Caustics → Underwater → Vignette。Vignette は
            //   水中での「密閉感・深海感・水圧」の演出）
            UnderwaterLook::SetupLight(postProcess, look, waterHeight, hasSunDir_ ? &sunDir_ : nullptr);
            UnderwaterLook::AddStack(postProcess);

            // 水中突入（ダイブ）時の勢い・スピード感の演出として RadialBlur を積む
            postProcess->AddEffect(Chaso::PostEffectType::RadialBlur);
            radialBlurTimer = radialBlurDuration;
            postProcess->SetRadialBlurWidth(radialBlurMaxWidth);

            // 遷移時（Dive/水上→水中）：水面のラインが下から上へ抜け、レンズに残った気泡が浮力と走行風で外へ抜けていく
            // 負のスピード値で上方向（気泡）
            StartScreenDroplets(postProcess, kDropletDiveSpeed, Chaso::ScreenDropletSim::Mode::Dive);

            // 着水の衝撃：一瞬だけ暗く沈む
            waterFlash_.Trigger(postProcess, diveFlashEv, diveFlashDuration);
        }
    }

    /// @brief 水中 → 水上へ出た瞬間の演出（SurfaceState の OnEnter から呼ぶ）
    void PlayEmergeFx() {
        if (Chaso::Entity* self = GetEntity()) {
            self->SetTag("is_underwater", 0);
        }
        Chaso::Log::Print("[Event] Transition to Surface (Emerge)");
        if (auto* postProcess = Chaso::GetRenderContext().GetPostProcess()) {
            // 出水（浮上）時も一時的にスピードブラーを発生させ離脱の爽快な衝撃を演出
            postProcess->AddEffect(Chaso::PostEffectType::RadialBlur);
            radialBlurTimer = radialBlurDuration * BlurStrength::kEmerge;
            postProcess->SetRadialBlurWidth(radialBlurMaxWidth * BlurStrength::kEmerge);

            // 出水時（Emerge/水中→水上）：レンズを覆った水膜が中央から割れて引き、残った水滴が重力と走行風で外へ流れ出る
            // 正のスピード値で下方向（重力）
            StartScreenDroplets(postProcess, kDropletEmergeSpeed, Chaso::ScreenDropletSim::Mode::Surface);

            // 水面を抜けた解放感：一瞬だけ白く飛ぶ
            waterFlash_.Trigger(postProcess, emergeFlashEv, emergeFlashDuration);
        }
    }

    /// @brief 死亡したことをシーン側へ "game_over" タグで通知する（DeadState の OnEnter から呼ぶ）
    void NotifyGameOver() {
        if (Chaso::Entity* self = GetEntity()) {
            self->SetTag("game_over", 1);
        }
    }

    /// @brief 墨隠れを出す（無敵を始め、黒いバリアを張り、足もとの水面に墨を落とす）
    void StartInkCloak() {
        BumpStat("stat_cloak");
        cloakTimer_ = cloakDuration;
        cloakElapsed_ = 0.0f;
        cloakCooldownTimer_ = cloakCooldown;
        justThisCloak_ = false;
        barrierReleaseTimer_ = 0.0f;
        // 吐いた反動で軽く揺らす（射撃と同じくらい）
        currentCameraShake = (std::max)(currentCameraShake, shakeMax);

        // 水上にいるときは足もとの水面に墨を広げ、吐いた勢いで波紋も立てる（一人称でも下を見れば分かる）
        if (!IsUnderwater()) {
            if (auto* tr = GetComponent<Chaso::TransformComponent>()) {
                Chaso::AddInkSourceAtWorld(tr->position.x, tr->position.z, CloakWaterFx::kInkRadius, CloakWaterFx::kInkAmount);
                Chaso::AddWaveSourceAtWorld(tr->position.x, tr->position.z, CloakWaterFx::kWaveRadius, CloakWaterFx::kWaveStrength);
            }
        }
    }

    /// @brief 墨のバリア（ポストエフェクト InkBarrier）を今の墨隠れの状態に合わせて積む・外す（毎フレーム）
    /// @param pp 反映先の PostProcess（nullptr なら何もしない）
    /// @details 張る瞬間は網目が中央から画面の外へ広がり（kBarrierFormTime）、
    ///          隠れ終わったら kBarrierReleaseDuration かけて薄れて消える。直前回避の間は網目が金色になる。
    void UpdateInkBarrierFx(Chaso::PostProcess* pp) {
        if (!pp) return;
        float strength = 0.0f;
        float front = kBarrierFrontFull; // 2 = 画面全体に広がりきっている
        if (cloakTimer_ > 0.0f) {
            const float f = Chaso::Clamp(cloakElapsed_ / kBarrierFormTime, 0.0f, 1.0f);
            const float ease = 1.0f - (1.0f - f) * (1.0f - f);
            strength = kBarrierStartStrength + kBarrierGrowStrength * ease;
            front = (f < 1.0f) ? kBarrierFrontReach * ease : kBarrierFrontFull;
        } else if (barrierReleaseTimer_ > 0.0f) {
            const float p = 1.0f - Chaso::Clamp(barrierReleaseTimer_ / kBarrierReleaseDuration, 0.0f, 1.0f);
            strength = (1.0f - p) * (1.0f - p);
        }
        // 大墨：墨の膜が中央から一気に画面の外まで広がり、薄れて消える（墨隠れより濃ければこちらを出す）
        if (bombFxTimer_ > 0.0f) {
            const float p = 1.0f - Chaso::Clamp(bombFxTimer_ / kBombFxDuration, 0.0f, 1.0f);
            const float f = Chaso::Clamp(p * kBombBarrierSpreadSpeed, 0.0f, 1.0f); // 最初の 1/3 で広がりきる
            const float bombStrength = 1.0f - p;
            if (bombStrength > strength) {
                strength = bombStrength;
                front = (f < 1.0f) ? kBarrierFrontReach * (1.0f - (1.0f - f) * (1.0f - f)) : kBarrierFrontFull;
            }
        }
        const float just = (justFxTimer_ > 0.0f)
            ? Chaso::Clamp(justFxTimer_ / kJustFxDuration * 2.0f, 0.0f, 1.0f) : 0.0f;

        if (strength > 0.0f) {
            if (!pp->HasEffect(Chaso::PostEffectType::InkBarrier)) pp->AddEffect(Chaso::PostEffectType::InkBarrier);
            pp->SetInkBarrier(strength * barrierStrength, front, just);
            barrierActive_ = true;
        } else if (barrierActive_) {
            pp->SetInkBarrier(0.0f, kBarrierFrontFull, 0.0f);
            pp->RemoveEffect(Chaso::PostEffectType::InkBarrier);
            barrierActive_ = false;
        }
    }

    /// @brief 墨隠れ中に攻撃（弾・墨）を受けた。出した直後なら直前回避にする
    /// @details AliveState::TakeDamage と墨の受け取り（pending_ink）から呼ぶ。どちらも無効にしたうえで呼ぶ。
    void OnAttackWhileCloaked() {
        if (justThisCloak_ || cloakElapsed_ > cloakJustWindow) return;
        justThisCloak_ = true;
        ++justCount_;
        BumpStat("stat_just");
        score += justScoreBonus;
        counterTimer_ = counterDuration;
        justFxTimer_ = kJustFxDuration;
        // 決めたらすぐ次を出せるようにする（攻めの回避を続けられる）
        cloakCooldownTimer_ = 0.0f;
        AddInkGauge(gaugeOnJust);
        ShowPopup("墨隠れ　見切り！", PopupColor::kJust);
        Chaso::Time::Get().SlowMotion(justSlowScale, justSlowSeconds, justSlowRecover);
        // 着水と同じスピードブラーを短く掛けて「すり抜けた」感じを出す
        KickRadialBlur(BlurStrength::kJust);
        Chaso::Log::Print("[RailShooterController] just ink cloak");
    }

    /// @brief 行動の回数を自分のタグに 1 足す（チュートリアル（TutorialScript）が見て、できたかを判定する）
    /// @param key タグ名（stat_shots / stat_weapon_switch / stat_cloak / stat_just / stat_dive /
    ///            stat_lock_volley / stat_deflect / stat_bomb）
    void BumpStat(const char* key) {
        if (Chaso::Entity* self = GetEntity()) self->SetTag(key, self->GetTagInt(key, 0) + 1);
    }

    /// @brief スピードブラーを短く掛ける（直前回避・大墨・八腕ロックオンで共通）
    /// @param strength 幅の倍率（1 で着水と同じ）
    void KickRadialBlur(float strength) {
        if (auto* postProcess = Chaso::GetRenderContext().GetPostProcess()) {
            postProcess->AddEffect(Chaso::PostEffectType::RadialBlur);
            radialBlurTimer = radialBlurDuration;
            postProcess->SetRadialBlurWidth(radialBlurMaxWidth * strength);
        }
    }

    /// @brief 照準の上に行動の文字を出す
    /// @param text  文字
    /// @param color 色
    void ShowPopup(const std::string& text, const Chaso::Vector4& color) {
        popupText_ = text;
        popupColor_ = color;
        popupTimer_ = kPopupDuration;
    }

    /// @brief 行動で得たスコアを足す（直前回避のあとの反撃中は倍）
    /// @param points 足すスコア
    void AddActionScore(int points) {
        score += (counterTimer_ > 0.0f) ? points * counterScoreMultiplier : points;
    }

    /// @brief 墨ゲージを溜める（満タンを超えない）
    /// @param amount 溜める量
    void AddInkGauge(float amount) {
        const bool wasFull = (inkGauge_ >= kInkGaugeMax);
        inkGauge_ = (std::min)(kInkGaugeMax, inkGauge_ + amount);
        if (!wasFull && inkGauge_ >= kInkGaugeMax) {
            Chaso::Log::Print("[RailShooterController] ink gauge full (bomb ready)");
        }
    }

    /// @brief カメラの位置と向き（右・上・前）を前フレームのビュー行列から取る（UpdateWaterWindow と同じ）
    /// @param pos   [out] カメラの位置
    /// @param right [out] 右
    /// @param up    [out] 上
    /// @param fwd   [out] 前
    static void CameraBasis(Chaso::Vector3& pos, Chaso::Vector3& right, Chaso::Vector3& up, Chaso::Vector3& fwd) {
        const Chaso::Matrix4x4 viewInv = Inverse(Chaso::GetRenderContext().View());
        pos = { viewInv.m[3][0], viewInv.m[3][1], viewInv.m[3][2] };
        right = { viewInv.m[0][0], viewInv.m[0][1], viewInv.m[0][2] };
        up = { viewInv.m[1][0], viewInv.m[1][1], viewInv.m[1][2] };
        fwd = { viewInv.m[2][0], viewInv.m[2][1], viewInv.m[2][2] };
    }

    /// @brief 敵の狙う点（コライダーの中心。無ければ Transform の位置）
    /// @param e 敵
    /// @param out [out] 狙う点
    /// @return Transform があれば true
    static bool EnemyAimPoint(Chaso::Entity& e, Chaso::Vector3& out) {
        auto* tr = e.GetComponent<Chaso::TransformComponent>();
        if (!tr) return false;
        out = tr->position;
        if (auto* col = e.GetComponent<Chaso::ColliderComponent>()) {
            out = { out.x + col->center.x * tr->scale.x, out.y + col->center.y * tr->scale.y,
                    out.z + col->center.z * tr->scale.z };
        }
        return true;
    }

    /// @brief 生きている敵か（is_enemy が付いていて、破棄待ちでない）
    /// @param e 調べるエンティティ（nullptr 可）
    /// @return 生きている敵なら true
    static bool IsLiveEnemy(const Chaso::Entity* e) {
        return e && e->IsActive() && !e->IsPendingDestroy() && e->GetTagInt("is_enemy", 0) == 1;
    }

    // ------------------------------------------------------------------------
    // 八腕ロックオン
    // ------------------------------------------------------------------------

    /// @brief ロックオンのボタンを押している間は照準でなぞった敵をマークし、離したら追尾弾を撃つ（毎フレーム）
    /// @param pressed ボタンを押しているか
    /// @param screenW 画面の幅（ピクセル）
    /// @param screenH 画面の高さ（ピクセル）
    void UpdateLockOn(bool pressed, float screenW, float screenH) {
        Chaso::Scene* scene = GetScene();
        if (!scene) return;
        const float realDt = Chaso::Time::Get().UnscaledDeltaTime();

        // 倒れた・消えた敵はマークから外す
        locks_.erase(std::remove_if(locks_.begin(), locks_.end(), [&](const LockTarget& l) {
            auto e = scene->FindEntityByGuid(l.guid);
            return !IsLiveEnemy(e.get());
        }), locks_.end());
        for (auto& l : locks_) l.age += realDt;

        if (pressed && !IsDead()) {
            lockHeld_ = true;
            if (static_cast<int>(locks_.size()) >= kMaxLocks) return;

            auto& ctx = Chaso::GetRenderContext();
            const Chaso::Matrix4x4 viewProj = Multiply(ctx.View(), ctx.Proj());
            const float s = (std::min)(screenW / kDesignW, screenH / kDesignH);
            const float r = lockRadiusPx * s;
            Chaso::Vector3 camPos{}, right{}, up{}, fwd{};
            CameraBasis(camPos, right, up, fwd);

            for (auto& e : scene->GetEntities()) {
                if (!IsLiveEnemy(e.get())) continue;
                if (e->GetTagInt("current_hp", 1) <= 0) continue;
                const uint64_t guid = e->Guid();
                bool already = false;
                for (const auto& l : locks_) {
                    if (l.guid == guid) { already = true; break; }
                }
                if (already) continue;

                Chaso::Vector3 p{};
                if (!EnemyAimPoint(*e, p)) continue;
                // カメラの後ろは除く（クリップ空間の w が小さい）
                const float w = p.x * viewProj.m[0][3] + p.y * viewProj.m[1][3] + p.z * viewProj.m[2][3] + viewProj.m[3][3];
                if (w < kMinClipW) continue;
                const Chaso::Vector3 sp = Chaso::CameraMath::WorldToScreenPoint(p, { screenW, screenH }, ctx.View(), ctx.Proj());
                const float dx = sp.x - cursorPosition.x;
                const float dy = sp.y - cursorPosition.y;
                if (dx * dx + dy * dy > r * r) continue;
                // 岩の陰の敵はマークしない
                if (RaycastTerrain(scene, camPos, p)) continue;

                locks_.push_back({ guid, 0.0f });
                AddInkGauge(gaugePerLock);
                if (static_cast<int>(locks_.size()) >= kMaxLocks) break;
            }
        } else if (lockHeld_) {
            lockHeld_ = false;
            if (!locks_.empty()) FireLockVolley();
            locks_.clear();
        }
    }

    /// @brief マークした敵へ追尾弾をまとめて撃つ（照準のまわりへ腕のように広げて出す）
    void FireLockVolley() {
        const int n = static_cast<int>(locks_.size());
        if (n <= 0) return;
        Chaso::Vector3 camPos{}, right{}, up{}, fwd{};
        CameraBasis(camPos, right, up, fwd);
        const int damageBonus = lockShotDamageBonus + ((counterTimer_ > 0.0f) ? counterDamageBonus : 0);
        for (int i = 0; i < n; ++i) {
            // 腕の向き：照準を中心に等間隔の放射状（1 本目は真上）
            const float a = kHalfPi + kTwoPi * static_cast<float>(i) / static_cast<float>(n);
            const float ca = std::cos(a) * lockShotSpread;
            const float sa = std::sin(a) * lockShotSpread;
            const Chaso::Vector3 dir = { fwd.x + right.x * ca + up.x * sa,
                                      fwd.y + right.y * ca + up.y * sa,
                                      fwd.z + right.z * ca + up.z * sa };
            const Chaso::Vector3 origin = { camPos.x + fwd.x * p_.lockMuzzleForward,
                                            camPos.y + fwd.y * p_.lockMuzzleForward - p_.lockMuzzleDown,
                                            camPos.z + fwd.z * p_.lockMuzzleForward };
            SpawnPlayerBullet(origin, dir, lockShotSpeed, p_.lockShotScale, kBulletTypeNormal, damageBonus,
                              locks_[static_cast<size_t>(i)].guid, p_.homingLifetime, kHomingBulletColor);
        }

        // 同時に多くマークするほど大きなボーナス
        if (n >= kMinLocksForBonus) {
            const int bonus = lockBonusPerPair * n * (n - 1);
            AddActionScore(bonus);
            char buf[48];
            std::snprintf(buf, sizeof(buf), "%d 連ロック　+%d", n, bonus);
            ShowPopup(buf, PopupColor::kLock);
        }
        currentRecoil = recoilMax * p_.lockRecoilScale;
        currentCameraShake = (std::max)(currentCameraShake, shakeMax * p_.lockShakeScale);
        if (n >= kMaxLocks) KickRadialBlur(BlurStrength::kLockFull); // 8 本の腕を全部使い切ったときだけ一押し
        BumpStat("stat_lock_volley");
    }

    // ------------------------------------------------------------------------
    // 弾き返し
    // ------------------------------------------------------------------------

    /// @brief 撃ち落とした敵弾（PlayerActions に積まれたもの）ごとに、撃った敵へ追尾する墨弾を返す（毎フレーム）
    void ProcessDeflects() {
        PlayerActions::TakeDeflects(deflectBuf_);
        if (deflectBuf_.empty() || IsDead()) return;
        Chaso::Scene* scene = GetScene();
        if (!scene) return;

        bool any = false;
        for (const auto& d : deflectBuf_) {
            // 返し先：撃った敵がまだ生きていればそれ、いなければ撃ち落とした位置にいちばん近い敵
            std::shared_ptr<Chaso::Entity> target;
            if (d.owner != 0) {
                target = scene->FindEntityByGuid(d.owner);
                if (!IsLiveEnemy(target.get())) target.reset();
            }
            if (!target) {
                float best = deflectSearchRadius * deflectSearchRadius;
                for (auto& e : scene->GetEntities()) {
                    if (!IsLiveEnemy(e.get())) continue;
                    Chaso::Vector3 p{};
                    if (!EnemyAimPoint(*e, p)) continue;
                    const float dx = p.x - d.position.x, dy = p.y - d.position.y, dz = p.z - d.position.z;
                    const float d2 = dx * dx + dy * dy + dz * dz;
                    if (d2 < best) { best = d2; target = e; }
                }
            }
            if (!target) continue;

            Chaso::Vector3 aim{};
            if (!EnemyAimPoint(*target, aim)) continue;
            const Chaso::Vector3 dir = { aim.x - d.position.x, aim.y - d.position.y, aim.z - d.position.z };
            SpawnPlayerBullet(d.position, dir, deflectShotSpeed, p_.deflectShotScale, kBulletTypeNormal,
                              deflectDamageBonus + ((counterTimer_ > 0.0f) ? counterDamageBonus : 0),
                              target->Guid(), p_.homingLifetime, kHomingBulletColor);
            ++deflectCount_;
            BumpStat("stat_deflect");
            AddActionScore(deflectScore);
            AddInkGauge(gaugeOnDeflect);
            any = true;
        }
        if (any) {
            ShowPopup("弾き返し！", PopupColor::kDeflect);
            // 弾き返した瞬間をほんの一瞬止めて、手応えを出す
            Chaso::Time::Get().HitStop(p_.deflectHitStop, kHitStopScale);
        }
    }

    // ------------------------------------------------------------------------
    // 大墨
    // ------------------------------------------------------------------------

    /// @brief 大墨を撃つ（墨ゲージを使い切り、墨の大玉を照準の先へ吐く）
    /// @details 大玉は山なりに飛び、敵・岩・水面に当たるか bombShellFuse 秒で弾ける（DetonateInkBomb）。
    ///          吐いた瞬間から弾けたあと bombInvincible 秒までは無敵。
    void FireInkBomb() {
        Chaso::Scene* scene = GetScene();
        if (!scene || bombShellFlying_) return;
        inkGauge_ = 0.0f;
        bombInvincibleTimer_ = bombShellFuse + bombInvincible;
        BumpStat("stat_bomb");

        Chaso::Vector3 camPos{}, right{}, up{}, fwd{};
        CameraBasis(camPos, right, up, fwd);

        // 口元（照準の少し下）から、照準の向きへ山なりに吐く
        bombShellPos_ = { camPos.x + fwd.x * p_.bombMouthForward - up.x * p_.bombMouthDown,
                          camPos.y + fwd.y * p_.bombMouthForward - up.y * p_.bombMouthDown,
                          camPos.z + fwd.z * p_.bombMouthForward - up.z * p_.bombMouthDown };
        bombShellVel_ = { fwd.x * bombShellSpeed + up.x * bombShellLift,
                          fwd.y * bombShellSpeed + up.y * bombShellLift,
                          fwd.z * bombShellSpeed + up.z * bombShellLift };
        bombShellAge_ = 0.0f;
        bombShellTrailTimer_ = 0.0f;
        bombShellFromAir_ = (bombShellPos_.y > waterHeight);
        bombShellFlying_ = true;

        if (Chaso::Entity* shell = EnsureBombShell(scene)) {
            shell->SetActive(true);
            PlaceBombShell(*shell, p_.bombShellStartScale);
        }

        // 吐いた反動：照準が大きく開き、カメラが揺れ、一瞬だけブラー
        currentRecoil = recoilMax * p_.bombRecoilScale;
        currentCameraShake = (std::max)(currentCameraShake, shakeMax * p_.bombFireShakeScale);
        KickRadialBlur(BlurStrength::kBombFire);

        // 口元から墨のしぶきを前へ散らす（目の前を塞がないよう 3m 先から、小さく）
        if (bombShellFromAir_) {
            for (int i = 0; i < BombFx::kSprayCount; ++i) {
                Chaso::EffectParticleSpawn drop;
                drop.kind = Chaso::EffectParticleKind::InkDrop;
                drop.position = { camPos.x + fwd.x * BombFx::kSprayForward,
                                  camPos.y + fwd.y * BombFx::kSprayForward - BombFx::kSprayDown,
                                  camPos.z + fwd.z * BombFx::kSprayForward };
                drop.scale = BombFx::kSprayScale * ((i % BombFx::kSprayBigEvery == 0) ? BombFx::kSprayBigScale : 1.0f);
                drop.color = kInkBulletColor;
                drop.impactFactor = BombFx::kSprayImpact;
                Chaso::SpawnEffectParticle(drop);
            }
        }
    }

    /// @brief 大玉のエンティティを用意する（無ければ作る）
    /// @param scene 作るシーン
    /// @return 大玉のエンティティ（作れなければ nullptr）
    Chaso::Entity* EnsureBombShell(Chaso::Scene* scene) {
        std::shared_ptr<Chaso::Entity> e = bombShell_.lock();
        if (e && !e->IsPendingDestroy()) return e.get();
        e = scene->CreateEntity("InkBombShell");
        if (!e) return nullptr;
        e->SetParentGuid(GetBulletsFolder(scene));
        auto& tr = e->AddComponent<Chaso::TransformComponent>();
        tr.position = bombShellPos_;
        tr.scale = { p_.bombShellStartScale, p_.bombShellStartScale, p_.bombShellStartScale };
        auto& pm = e->AddComponent<Chaso::PrimitiveMeshComponent>();
        pm.type = Chaso::PrimitiveType::Sphere;
        pm.meshHandle = Chaso::GenerateSphere(1.0f);
        pm.drawStyle = Chaso::PrimitiveDrawStyle::Default;
        pm.color = kHomingBulletColor; // 自機の追尾弾と同じ、紫を帯びた墨
        scene->InitDynamicEntityRuntime(*e);
        bombShell_ = e;
        return e.get();
    }

    /// @brief 大玉の位置・大きさを Transform とメッシュへ書く
    /// @param shell 大玉のエンティティ
    /// @param scale 大きさ（ぷるぷる脈打たせる前の値）
    void PlaceBombShell(Chaso::Entity& shell, float scale) {
        auto* tr = shell.GetComponent<Chaso::TransformComponent>();
        if (!tr) return;
        // 墨の塊らしく、飛びながら縦横に脈打たせる
        const float wob = std::sin(bombShellAge_ * BombFx::kWobbleFreq) * BombFx::kWobbleAmp;
        tr->position = bombShellPos_;
        tr->scale = { scale * (1.0f + wob), scale * (1.0f - wob), scale * (1.0f + wob) };
        // 出した瞬間に前の位置で一瞬描かれないよう、メッシュの位置もすぐ合わせる
        if (auto* pm = shell.GetComponent<Chaso::PrimitiveMeshComponent>()) {
            if (pm->meshHandle >= 0) {
                if (auto* pmTr = Chaso::GetPrimitiveMeshTransformPtr(pm->meshHandle)) pmTr->translation = tr->position;
            }
        }
    }

    /// @brief 飛んでいる大玉を進め、尾を引かせ、当たったら弾けさせる（毎フレーム）
    /// @param deltaTime ゲーム時間の経過秒数
    void UpdateBombShell(float deltaTime) {
        if (!bombShellFlying_) return;
        Chaso::Scene* scene = GetScene();
        if (!scene) return;

        const Chaso::Vector3 prev = bombShellPos_;
        bombShellAge_ += deltaTime;
        bombShellVel_.y += bombShellGravity * deltaTime;
        bombShellPos_ = { prev.x + bombShellVel_.x * deltaTime,
                          prev.y + bombShellVel_.y * deltaTime,
                          prev.z + bombShellVel_.z * deltaTime };

        // 大きさ：吐いた直後は小さく、0.12 秒で大きくなる（画面の真ん中を塞がない）
        const float grow = Chaso::Clamp(bombShellAge_ / BombFx::kGrowTime, 0.0f, 1.0f);
        const float scale = p_.bombShellStartScale + (bombShellScale - p_.bombShellStartScale) * grow;
        std::shared_ptr<Chaso::Entity> shell = bombShell_.lock();
        if (shell) PlaceBombShell(*shell, scale);

        // 墨の尾：煙を引き、ときどき墨の粒をこぼす（粒は水面に落ちると墨の点を残す）
        bombShellTrailTimer_ += deltaTime;
        if (bombShellTrailTimer_ >= BombFx::kTrailInterval) {
            bombShellTrailTimer_ = 0.0f;
            Chaso::Vector3 camPos{}, right{}, up{}, fwd{};
            CameraBasis(camPos, right, up, fwd);
            const float cx = bombShellPos_.x - camPos.x, cy = bombShellPos_.y - camPos.y, cz = bombShellPos_.z - camPos.z;
            if (cx * cx + cy * cy + cz * cz > BombFx::kTrailMinCamDist * BombFx::kTrailMinCamDist) {
                Chaso::EffectParticleSpawn cloud;
                cloud.kind = Chaso::EffectParticleKind::InkCloud;
                cloud.position = prev;
                cloud.scale = BombFx::kTrailCloudScale * scale;
                cloud.color = BombFx::kTrailCloudColor;
                cloud.impactFactor = BombFx::kTrailCloudImpact;
                Chaso::SpawnEffectParticle(cloud);
                if (bombShellPos_.y > waterHeight) {
                    Chaso::EffectParticleSpawn drop;
                    drop.kind = Chaso::EffectParticleKind::InkDrop;
                    drop.position = prev;
                    drop.scale = BombFx::kTrailDropScale;
                    drop.color = kInkBulletColor;
                    drop.impactFactor = BombFx::kTrailDropImpact;
                    Chaso::SpawnEffectParticle(drop);
                }
            }
        }

        // 弾ける条件：時間切れ・水面に落ちた・岩に当たった・敵のそば
        bool detonate = (bombShellAge_ >= bombShellFuse);
        if (!detonate && bombShellFromAir_ && bombShellPos_.y <= waterHeight) {
            bombShellPos_.y = waterHeight;
            detonate = true;
        }
        if (!detonate && RaycastTerrain(scene, prev, bombShellPos_)) detonate = true;
        if (!detonate) {
            const float hitR = p_.bombShellHitRadius + bombShellScale;
            for (auto& e : scene->GetEntities()) {
                if (!IsLiveEnemy(e.get())) continue;
                Chaso::Vector3 p{};
                if (!EnemyAimPoint(*e, p)) continue;
                const float dx = p.x - bombShellPos_.x, dy = p.y - bombShellPos_.y, dz = p.z - bombShellPos_.z;
                if (dx * dx + dy * dy + dz * dz <= hitR * hitR) { detonate = true; break; }
            }
        }
        if (detonate) {
            bombShellFlying_ = false;
            if (shell) shell->SetActive(false);
            DetonateInkBomb(bombShellPos_);
        }
    }

    /// @brief 大玉が弾けた：大墨の本体（ダメージ・敵弾を消す・水面の墨・画面の墨の波）
    /// @param at 弾けた位置（ワールド座標）
    /// @details まわりの敵へダメージを積み、敵弾を消し（PlayerActions::BombSerial を進める）、
    ///          前方の水面一帯を墨で染めて大きな波紋を立てる。画面は墨のバリアが一気に広がる演出。
    void DetonateInkBomb(const Chaso::Vector3& at) {
        Chaso::Scene* scene = GetScene();
        if (!scene) return;
        ++PlayerActions::BombSerial(); // 敵弾はこれを見て消える
        bombFxTimer_ = kBombFxDuration;
        bombInvincibleTimer_ = (std::max)(bombInvincibleTimer_, bombInvincible);

        Chaso::Vector3 camPos{}, right{}, up{}, fwd{};
        CameraBasis(camPos, right, up, fwd);

        // 弾けた所に、大玉そのものの墨をはじけさせる（煙と粒）
        for (int i = 0; i < BombFx::kBurstCloudCount; ++i) {
            const float a = kTwoPi * static_cast<float>(i) / static_cast<float>(BombFx::kBurstCloudCount);
            Chaso::EffectParticleSpawn cloud;
            cloud.kind = Chaso::EffectParticleKind::InkCloud;
            cloud.position = { at.x + std::cos(a) * BombFx::kBurstCloudRadius,
                               at.y + BombFx::kBurstCloudLift * static_cast<float>(i % 2),
                               at.z + std::sin(a) * BombFx::kBurstCloudRadius };
            cloud.scale = BombFx::kBurstCloudScale;
            cloud.color = BombFx::kBurstCloudColor;
            cloud.impactFactor = BombFx::kBurstCloudImpact;
            Chaso::SpawnEffectParticle(cloud);
        }
        if (at.y >= waterHeight - BombFx::kSurfaceMargin) {
            for (int i = 0; i < BombFx::kBurstDropCount; ++i) {
                Chaso::EffectParticleSpawn drop;
                drop.kind = Chaso::EffectParticleKind::InkDrop;
                drop.position = { at.x, (std::max)(at.y, waterHeight + BombFx::kSurfaceMargin), at.z };
                drop.scale = BombFx::kBurstDropScale *
                             ((i % BombFx::kBurstDropBigEvery == 0)
                                  ? BombFx::kBurstDropBigScale
                                  : (1.0f + BombFx::kBurstDropStep * static_cast<float>(i % BombFx::kBurstDropSteps)));
                drop.color = kInkBulletColor;
                drop.impactFactor = BombFx::kBurstDropImpact;
                Chaso::SpawnEffectParticle(drop);
            }
        }

        // まわりの敵へダメージ
        int hits = 0;
        for (auto& e : scene->GetEntities()) {
            if (!IsLiveEnemy(e.get())) continue;
            Chaso::Vector3 p{};
            if (!EnemyAimPoint(*e, p)) continue;
            const float dx = p.x - camPos.x, dy = p.y - camPos.y, dz = p.z - camPos.z;
            if (dx * dx + dy * dy + dz * dz > bombRadius * bombRadius) continue;
            e->SetTag("pending_damage", e->GetTagInt("pending_damage", 0) + bombDamage);
            ++hits;
        }
        AddActionScore(bombScorePerHit * hits);

        // 前方の水面一帯を墨で染め、波紋を立て、墨の煙を上げる（カメラから 12m 以上離して画面を塞がない）
        float hx = fwd.x, hz = fwd.z;
        const float hl = std::sqrt(hx * hx + hz * hz);
        if (hl > kDirEpsilon) { hx /= hl; hz /= hl; } else { hx = 0.0f; hz = 1.0f; }
        const float rx = hz, rz = -hx; // 水平の横
        for (int i = 0; i < BombFx::kSeaSpotCount; ++i) {
            const float f = BombFx::kSeaSpotNear + BombFx::kSeaSpotRowStep * static_cast<float>(i % BombFx::kSeaSpotRows);
            const float side = (static_cast<float>(i / BombFx::kSeaSpotRows) - 1.0f) * BombFx::kSeaSpotSideStep +
                               ((i % 2) ? BombFx::kSeaSpotJitter : -BombFx::kSeaSpotJitter);
            const float x = camPos.x + hx * f + rx * side;
            const float z = camPos.z + hz * f + rz * side;
            Chaso::AddInkSourceAtWorld(x, z, BombFx::kSeaInkRadius, BombFx::kSeaInkAmount);
            Chaso::AddWaveSourceAtWorld(x, z, BombFx::kSeaWaveRadius, BombFx::kSeaWaveStrength);
            Chaso::EffectParticleSpawn cloud;
            cloud.kind = Chaso::EffectParticleKind::InkCloud;
            cloud.position = { x, waterHeight + BombFx::kSeaCloudLift, z };
            cloud.scale = BombFx::kSeaCloudScale;
            cloud.color = BombFx::kSeaCloudColor;
            cloud.impactFactor = BombFx::kSeaCloudImpact;
            Chaso::SpawnEffectParticle(cloud);
        }

        // 手応え：一瞬止めて、大きく揺らし、ブラーと暗転
        Chaso::Time::Get().HitStop(p_.bombHitStop, kHitStopScale);
        currentCameraShake = shakeMax * p_.bombShakeScale;
        KickRadialBlur(BlurStrength::kBombBurst);
        waterFlash_.Trigger(Chaso::GetRenderContext().GetPostProcess(), BombFx::kFlashEv, BombFx::kFlashDuration);
        ShowPopup("大墨！", PopupColor::kBomb);
        Chaso::Log::Print("[RailShooterController] ink bomb hits=" + std::to_string(hits));
    }

    // ------------------------------------------------------------------------
    // 潜航
    // ------------------------------------------------------------------------

    /// @brief 潜り始める（水上にいるときだけ呼ぶ）
    void StartDive() {
        auto* tr = GetComponent<Chaso::TransformComponent>();
        if (!tr) return;
        diveTimer_ = 0.0f;
        diveCooldownTimer_ = diveCooldown;
        BumpStat("stat_dive");
        diveDodged_ = false;
        // 今の高さから、水面の diveDepth 下まで下げる量を決める
        diveAmplitude_ = (std::max)(p_.diveMinAmplitude, tr->position.y - waterHeight + diveDepth);
    }

    /// @brief 潜っている（無敵の）最中か
    /// @return 潜航中なら true
    bool IsDiving() const { return diveTimer_ >= 0.0f; }

    /// @brief 潜航を進め、カメラの上下のずらしを RailMovementScript へ渡す（毎フレーム）
    /// @param deltaTime ゲーム時間の経過秒数
    void UpdateDive(float deltaTime) {
        float offset = 0.0f;
        if (diveTimer_ >= 0.0f) {
            diveTimer_ += deltaTime;
            const float t = diveTimer_;
            const float total = diveDownTime + diveHoldTime + diveUpTime;
            auto smooth = [](float x) {
                x = Chaso::Clamp(x, 0.0f, 1.0f);
                return x * x * (3.0f - 2.0f * x);
            };
            float k = 0.0f;
            if (t < diveDownTime) k = smooth(t / (std::max)(diveDownTime, kMinDivePhaseTime));
            else if (t < diveDownTime + diveHoldTime) k = 1.0f;
            else k = 1.0f - smooth((t - diveDownTime - diveHoldTime) / (std::max)(diveUpTime, kMinDivePhaseTime));
            offset = -diveAmplitude_ * k;
            if (t >= total) {
                diveTimer_ = -1.0f;
                offset = 0.0f;
            }
        }
        if (Chaso::Entity* self = GetEntity()) self->SetTag("dive_offset_mm", TagCodec::ToMilli(offset));
    }

    /// @brief 潜っている最中に攻撃（弾・墨）を受けた：潜航回避にする（1 回の潜航で 1 回まで）
    void OnAttackWhileDiving() {
        if (diveDodged_) return;
        diveDodged_ = true;
        AddActionScore(diveDodgeScore);
        AddInkGauge(gaugeOnDiveDodge);
        ShowPopup("潜航回避！", PopupColor::kDiveDodge);
    }

    /// @brief 今の画面サイズから HUD の配置（1280x720 基準のレターボックス）を求める
    /// @return HUD の配置
    HudLayout MakeHudLayout() const {
        float screenW = kDesignW, screenH = kDesignH;
        auto& rc = Chaso::GetRenderContext();
        if (rc.Ctx() && rc.Ctx()->app) {
            screenW = static_cast<float>(rc.Ctx()->app->width);
            screenH = static_cast<float>(rc.Ctx()->app->height);
        }
        HudLayout layout;
        float s = (std::min)(screenW / kDesignW, screenH / kDesignH);
        if (s <= 0.0f) s = 1.0f;
        layout.s = s;
        layout.ox = (screenW - kDesignW * s) * 0.5f;
        layout.oy = (screenH - kDesignH * s) * 0.5f;
        layout.fs = (hudFontScale_ > 0.0f) ? (s / hudFontScale_) : 1.0f;
        return layout;
    }

    /// @brief 通常時の HUD 文字：左上にスコア（PlayingState が呼ぶ）
    /// @param layout HUD の配置
    void DrawScoreText(const HudLayout& layout) const {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "SCORE  %06d", score);
        layout.DrawShadowedText(scoreFont_, buf, HudText::kScoreX, HudText::kScoreY, HudText::kBaseColor, Chaso::TextAlign::Left);
    }

    /// @brief 死亡時の HUD 文字：画面中央に GAME OVER だけを出す（DeadState が呼ぶ）
    /// @param layout HUD の配置
    void DrawGameOverText(const HudLayout& layout) const {
        const float lh = (gameOverFont_ >= 0) ? Chaso::GetFontLineHeight(gameOverFont_, layout.fs) / layout.s : kGameOverPx;
        layout.DrawShadowedText(gameOverFont_, "GAME OVER", kDesignW * 0.5f, kDesignH * 0.5f - lh * 0.5f,
                                HudText::kGameOverColor, Chaso::TextAlign::Center);
    }

    /// @brief クリア時の HUD 文字（ClearedState が呼ぶ）
    /// @param layout HUD の配置
    /// @details 終点に着いたときの帯（OnRender の緑の帯。画面の 40%〜60%）に文字を載せる。
    ///            1 行目: STAGE CLEAR（最終面は ALL CLEAR）
    ///            2 行目: 第 N 面 ○○ 踏破 ／ スコア
    void DrawClearText(const HudLayout& layout) const {
        const StageProgress &prog = StageProgress::Get();
        const int stage = prog.Current();
        const bool finalStage = prog.IsFinalStage();
        const float titleH = (gameOverFont_ >= 0) ? Chaso::GetFontLineHeight(gameOverFont_, layout.fs) / layout.s : kGameOverPx;
        const float subH = (scoreFont_ >= 0) ? Chaso::GetFontLineHeight(scoreFont_, layout.fs) / layout.s : kScorePx;
        const float gap = HudText::kClearLineGap;
        const float top = kDesignH * 0.5f - (titleH + gap + subH) * 0.5f;
        layout.DrawShadowedText(gameOverFont_, finalStage ? "ALL CLEAR" : "STAGE CLEAR", kDesignW * 0.5f, top,
                                HudText::kClearTitleColor, Chaso::TextAlign::Center);

        std::string sub;
        if (stage >= 0) {
            sub = "第" + std::to_string(stage + 1) + "面　" + StageProgress::Info(stage).title +
                  (finalStage ? "　全航路 踏破" : "　踏破");
        } else {
            sub = "航路 踏破";
        }
        char scoreBuf[32];
        std::snprintf(scoreBuf, sizeof(scoreBuf), "　　SCORE %06d", score);
        sub += scoreBuf;
        layout.DrawShadowedText(scoreFont_, sub, kDesignW * 0.5f, top + titleH + gap, HudText::kBaseColor,
                                Chaso::TextAlign::Center);
    }

protected:
    /// @brief プレイヤータグ付け、設定・HUD フォントの読み込み、ポストエフェクト設定、水面高さ・光の向きの取得、開始時の水中状態の初期化を行う
    void OnCreate() override {
        // 敵弾などがタグで自機を識別できるようにする
        if (Chaso::Entity* self = GetEntity()) {
            self->SetTag("is_player", 1);
            self->SetTag("dive_offset_mm", 0);
        }
        // 前のシーンで積まれたまま受け取られなかった弾き返しは捨てる
        PlayerActions::DeflectQueue().clear();
        // 生死の状態は「プレイ中」から始める
        EnsureLifeState();
        // 感度・反転・音量の保存値（無ければ既定値）。最初の 1 フレームから反映させる
        GameSettings::Get().EnsureLoaded();

        // HUD フォント（PauseMenu と同じく、基準解像度のサイズ × 実解像度スケールでロード）
        {
            float w = kDesignW, h = kDesignH;
            auto& rc = Chaso::GetRenderContext();
            if (rc.Ctx() && rc.Ctx()->app && rc.Ctx()->app->width > 0 && rc.Ctx()->app->height > 0) {
                w = static_cast<float>(rc.Ctx()->app->width);
                h = static_cast<float>(rc.Ctx()->app->height);
            }
            hudFontScale_ = (std::min)(w / kDesignW, h / kDesignH);
            if (hudFontScale_ <= 0.0f) hudFontScale_ = 1.0f;
            scoreFont_ = Chaso::LoadFont(hudFontPath, std::round(kScorePx * hudFontScale_), kHudFontAtlasSize);
            gameOverFont_ = Chaso::LoadFont(hudFontPath, std::round(kGameOverPx * hudFontScale_), kHudFontAtlasSize);
            if (scoreFont_ < 0 || gameOverFont_ < 0) {
                Chaso::Log::Print("[RailShooterController] failed to load HUD font: " + hudFontPath);
            }
        }

        if (auto* postProcess = Chaso::GetRenderContext().GetPostProcess()) {
            // 全体的な視認性向上のため、深度ベースのアウトラインを常時有効化する
            postProcess->AddEffect(Chaso::PostEffectType::DepthBasedOutline);
            postProcess->SetOutlineColor(kOutlineColor);
            postProcess->SetOutlineThickness(kOutlineThickness);
        }

        // 水面の高さはシーンの WaterComponent から拾う（無ければ 0）
        // 光柱の向きはシーンの DirectionalLight から拾う（無ければ PostProcess の既定）
        waterHeight = 0.0f;
        float waterClarity = 0.0f; // 水中の輪郭線を薄めるのに使う（水が無ければ 0 = 薄めない）
        if (Chaso::Scene* scene = GetScene()) {
            for (auto& e : scene->GetEntities()) {
                if (!e) continue;
                if (auto* water = e->GetComponent<Chaso::WaterComponent>()) {
                    if (auto* wtr = e->GetComponent<Chaso::TransformComponent>()) waterHeight = wtr->position.y;
                    // Water.PS の屈折は clarity <= 0 のとき 3m として扱うので合わせる
                    waterClarity = (water->clarity > 0.0f) ? water->clarity : kDefaultWaterClarity;
                }
                if (auto* dl = e->GetComponent<Chaso::DirectionalLightComponent>()) {
                    if (dl->visible) { sunDir_ = dl->direction; hasSunDir_ = true; }
                }
            }
        }
        // 水中の物の輪郭線を、水の濁りに合わせて薄める（深い床の線だけ透けて見えないように）
        if (auto* postProcess = Chaso::GetRenderContext().GetPostProcess()) {
            postProcess->SetOutlineWaterFade(waterHeight, waterClarity);
        }

        // 最初から水中に置かれている場合（DeepRiseIntroScript が深海から始めるとき）は、
        // 着水の演出（ラジアルブラー・水滴）を出さずに、水中エフェクトだけ静かに積んで
        // 「ずっと水中にいた」状態から始める。ここでやらないと最初の Update で
        // 「水上 → 水中」と誤検出して、暗いはずの画面が一瞬明るく抜ける。
        if (auto* tr = GetComponent<Chaso::TransformComponent>()) {
            const bool startUnderwater = (tr->position.y < waterHeight);
            InitWaterState(startUnderwater); // 演出なしで状態だけ入れる
            transitionTimer = startUnderwater ? 1.0f : 0.0f;
            if (Chaso::Entity* self = GetEntity()) {
                self->SetTag("is_underwater", startUnderwater ? 1 : 0);
            }
            if (auto* postProcess = Chaso::GetRenderContext().GetPostProcess()) {
                UnderwaterLook::SetupLight(postProcess, look, waterHeight, hasSunDir_ ? &sunDir_ : nullptr);
                if (startUnderwater) {
                    UnderwaterLook::AddStack(postProcess);
                    UnderwaterLook::SetLerp(postProcess, 1.0f);
                    UnderwaterLook::ApplyFogByDepth(postProcess, look, waterHeight - tr->position.y);
                    Chaso::Log::Print("[RailShooterController] starts underwater (silent)");
                }
            }
        } else {
            // Transform が無いときは「水上」扱い（タグは付けない）
            InitWaterState(false);
        }
    }

    /// @brief 視点操作・射撃・被ダメージ・水中／水上の切り替え演出・HUD 用の状態更新を毎フレーム行う
    /// @param deltaTime 前フレームからの経過時間（秒）。0 のフレームはポーズ中として扱う
    void OnUpdate(float deltaTime) override {
        auto* input = Chaso::Input::GetInstance();

        // 視野角（設定画面の値）。CameraComponent::fovY はラジアン。
        // SyncMainCamera はポーズ中も毎フレーム射影行列を作り直すので、ポーズ中に
        // 設定画面で動かした値もその場で見える（dt の判定より前に置く）。
        // 編集モード（停止中）では書かない。書くとシーン JSON のカメラ設定を
        // プレイヤーの設定で上書き保存してしまう。
        if (Chaso::SceneContext* ctx = GetSceneContext(); ctx && ctx->IsPlaying()) {
            if (auto* cam = GetComponent<Chaso::CameraComponent>()) {
                cam->fovY = GameSettings::Get().FovRadians();
            }
        }

        if (deltaTime <= 0.0f) {
            // ポーズ（ESC メニュー）・エディタの一時停止・停止中は処理しない。
            // メニューやエディタをマウスで操作できるように、カーソルのロックだけは外しておく
            // （再開した次のフレームで自動的に戻る）
            UpdateCursorLock(input, false);
            wasInactive_ = true;
            return;
        }
        if (!input) return;

        // OnCreate より先に Update が来ても、プレイ中・水上から始める（以前の既定値と同じ）
        EnsureLifeState();
        if (!waterFsm_.HasState()) InitWaterState(false);

        // === カーソルロック ===
        UpdateCursorLock(input, true);

        // 再開した瞬間：「つづける」を押した指が離れるまで射撃しない
        if (wasInactive_) {
            wasInactive_ = false;
            suppressFireUntilRelease_ = true;
        }
        // 左クリック（メニューの操作）と "Fire" の割り当て（決定と同じキーにしている場合など）の両方が離れるまで
        if (suppressFireUntilRelease_ && !input->IsMousePressed(0) && !GameInput::Pressed(GameInput::kFire)) {
            suppressFireUntilRelease_ = false;
        }

        // 開始演出（DeepRiseIntroScript の浮上）中は、水中判定と HUD 以外を止める
        const bool introPlaying = (GetEntity() && GetEntity()->GetTagInt("intro_playing", 0) == 1);

        // === 無敵タイマー ===
        if (invincibleTimer > 0.0f) {
            invincibleTimer -= deltaTime;
        }

        // === 墨隠れ（回避） ===
        // 被弾（pending_damage）を拾うより前に受け付ける。後にすると、押したフレームに届いた弾が当たってしまう
        {
            const float realDt = Chaso::Time::Get().UnscaledDeltaTime();
            if (cloakTimer_ > 0.0f) {
                cloakTimer_ -= deltaTime;
                cloakElapsed_ += deltaTime;
                // 隠れ終わった瞬間：バリアを外へ広げながら解く
                if (cloakTimer_ <= 0.0f) barrierReleaseTimer_ = kBarrierReleaseDuration;
            }
            if (barrierReleaseTimer_ > 0.0f) barrierReleaseTimer_ -= realDt;
            if (cloakCooldownTimer_ > 0.0f) cloakCooldownTimer_ -= deltaTime;
            if (counterTimer_ > 0.0f) counterTimer_ -= realDt;
            if (justFxTimer_ > 0.0f) justFxTimer_ -= realDt;

            const bool clearChart = (GetEntity() && GetEntity()->GetTagInt("clear_chart_playing", 0) == 1);
            // マウスの割り当て（右クリック）は、エディタでインスペクタを触っているときは無視する
            const bool cloakPressed = GameInput::Triggered(GameInput::kInkCloak) &&
                                      (IsMouseForGame(input) || !GameInput::PressedByMouse(GameInput::kInkCloak));
            if (cloakPressed && !introPlaying && !clearChart && !IsDead() && cloakCooldownTimer_ <= 0.0f) {
                StartInkCloak();
            }

            // --- 大墨・潜航・墨ゲージ ---
            if (popupTimer_ > 0.0f) popupTimer_ -= realDt;
            if (bombFxTimer_ > 0.0f) bombFxTimer_ -= realDt;
            if (bombInvincibleTimer_ > 0.0f) bombInvincibleTimer_ -= deltaTime;
            if (diveCooldownTimer_ > 0.0f) diveCooldownTimer_ -= deltaTime;

            const bool canAct = !introPlaying && !clearChart && !IsDead() && !railFinished_;
            if (canAct) AddInkGauge(gaugePassiveRate * deltaTime); // 何もしなくてもゆっくり溜まる
            // チュートリアルが大墨を教えるときにゲージを満タンにする（読んだらタグは消す）
            if (Chaso::Entity* self = GetEntity(); self && self->GetTagInt("tutorial_fill_gauge", 0) == 1) {
                self->ClearTag("tutorial_fill_gauge");
                inkGauge_ = kInkGaugeMax;
            }

            // 大墨：ゲージが満タンのときだけ（大玉は決着後も飛び切って弾ける）
            if (canAct && inkGauge_ >= kInkGaugeMax && GameInput::Triggered(GameInput::kInkBomb)) {
                FireInkBomb();
            }
            UpdateBombShell(deltaTime);
            // 潜航：水上にいて、潜っていないときだけ
            if (canAct && !IsDiving() && !IsUnderwater() && diveCooldownTimer_ <= 0.0f &&
                GameInput::Triggered(GameInput::kDive)) {
                StartDive();
            }
            // 決着したら潜航を打ち切る（クリア・死亡の演出がカメラを動かすので、ずらしを残さない）
            if (IsDiving() && !canAct && !introPlaying) diveTimer_ = -1.0f;
            UpdateDive(deltaTime);
        }

        // === 水中判定とトランジション ===

        float depth = 0.0f; // 水面からの深さ（m）。水上なら 0
        if (auto* tr = GetComponent<Chaso::TransformComponent>()) {
            depth = (std::max)(waterHeight - tr->position.y, 0.0f);
            // 水面を跨いだかは今の状態（SurfaceState / UnderwaterState）が判定し、
            // 跨いだら次の状態の OnEnter で着水 / 出水の演出を出す
            waterFsm_.Update(*this, deltaTime);
        }

        // トランジションの更新（0=水上〜1=水中 へ transitionSpeed で近づける）
        const bool underwater = IsUnderwater();
        float targetTransition = underwater ? 1.0f : 0.0f;
        if (transitionTimer != targetTransition) {
            if (transitionTimer < targetTransition) {
                transitionTimer += transitionSpeed * deltaTime;
                if (transitionTimer > targetTransition) transitionTimer = targetTransition;
            } else {
                transitionTimer -= transitionSpeed * deltaTime;
                if (transitionTimer < targetTransition) transitionTimer = targetTransition;
            }

            if (auto* postProcess = Chaso::GetRenderContext().GetPostProcess()) {
                // 水上⇔水中は S 字カーブでブレンド（Underwater / Caustics / LightShaft を同じ値で）
                UnderwaterLook::SetLerp(postProcess, UnderwaterLook::SmoothStep01(transitionTimer));

                // 完全に水上に戻りきったらエフェクト自体をRemoveする
                if (transitionTimer == 0.0f && !underwater) {
                    UnderwaterLook::RemoveStack(postProcess);
                }
            }
        }

        // 水中にいる（または出入りの途中の）あいだは、深さに応じてフォグの色と距離を変える。
        // 水面直下は青く遠くまで見え、深くなるほど暗く近くしか見えない（深海）。
        if (underwater || transitionTimer > 0.0f) {
            if (auto* postProcess = Chaso::GetRenderContext().GetPostProcess()) {
                UnderwaterLook::ApplyFogByDepth(postProcess, look, depth);
            }
        }

        // === 露出フラッシュの減衰更新 ===
        waterFlash_.Update(Chaso::GetRenderContext().GetPostProcess(), deltaTime);

        // === RadialBlur タイマーの減衰更新（残り割合の 2 乗で幅を絞り、切れたら除去） ===
        if (radialBlurTimer > 0.0f) {
            radialBlurTimer -= deltaTime;
            if (auto* postProcess = Chaso::GetRenderContext().GetPostProcess()) {
                if (radialBlurTimer <= 0.0f) {
                    radialBlurTimer = 0.0f;
                    postProcess->RemoveEffect(Chaso::PostEffectType::RadialBlur);
                } else {
                    float progress = radialBlurTimer / radialBlurDuration;
                    postProcess->SetRadialBlurWidth(radialBlurMaxWidth * progress * progress);
                }
            }
        }

        // === レンズ水滴タイマーの減衰更新 ===
        if (dropletTimer > 0.0f) {
            dropletTimer -= deltaTime;
            if (auto* postProcess = Chaso::GetRenderContext().GetPostProcess()) {
                if (dropletTimer <= 0.0f) {
                    dropletTimer = 0.0f;
                    postProcess->RemoveEffect(Chaso::PostEffectType::ScreenDroplets);
                } else {
                    // 水滴が流れ落ちる間は強度を保ち、最後の 35% で水を痩せさせて消す
                    // （最初から薄めると、流れている最中の水滴まで透けてしまう）
                    const float progress = dropletTimer / dropletDuration;
                    const float x = (std::min)(1.0f, progress / kDropletFadeRatio);
                    float currentIntensity = x * x * (3.0f - 2.0f * x) * dropletMaxIntensity;
                    postProcess->SetScreenDropletsIntensity(currentIntensity);
                    postProcess->SetScreenDropletsSpeed(dropletSpeed);
                    postProcess->SetScreenDropletsDistortion(dropletDistortion);
                    postProcess->SetScreenDropletsScale(dropletScale);
                }
            }
        }

        // === ダメージ・スコア処理（他スクリプトがタグで積んだ値を取り出して反映し、タグを消す） ===
        Chaso::Entity* self = GetEntity();
        if (self) {
            int dmg = self->GetTagInt("pending_damage", 0);
            if (dmg > 0) {
                self->ClearTag("pending_damage");
                TakeDamage(dmg);
            }
            int scoreAdd = self->GetTagInt("score_add", 0);
            if (scoreAdd > 0) {
                self->ClearTag("score_add");
                // 直前回避のあとの反撃中は倍で入る
                score += (counterTimer_ > 0.0f) ? scoreAdd * counterScoreMultiplier : scoreAdd;
            }
            // タコの墨（強さ×100 の整数。1 フレームに複数当たったら 1 発ずつ貼る）
            // 合算値を 100（=強さ 1.0）ずつに分けて AddHit し、墨を受けたらカメラも揺らす
            int inkHit = self->GetTagInt("pending_ink", 0);
            if (inkHit > 0) {
                self->ClearTag("pending_ink");
                if (cloakTimer_ > 0.0f) {
                    // 墨隠れ中は自分の墨に紛れて、相手の墨は貼り付かない
                    if (!IsDead()) OnAttackWhileCloaked();
                } else if (IsDiving()) {
                    // 潜っている間は墨も届かない
                    if (!IsDead()) OnAttackWhileDiving();
                } else if (bombInvincibleTimer_ > 0.0f) {
                    // 大墨を撃った直後は墨も受けない
                } else if (!IsDead()) {
                    while (inkHit > 0) {
                        const int one = (std::min)(inkHit, kInkTagUnit);
                        ink.AddHit(static_cast<float>(one) / static_cast<float>(kInkTagUnit));
                        inkHit -= one;
                    }
                    currentCameraShake = (std::max)(currentCameraShake, shakeMax * p_.inkHitShakeScale);
                }
            }
        }
        ink.Update(Chaso::GetRenderContext().GetPostProcess(), deltaTime, IsUnderwater());

        // 撃ち落とした敵弾を、撃った敵へ弾き返す
        ProcessDeflects();
        UpdateInkBarrierFx(Chaso::GetRenderContext().GetPostProcess());

        // 水面の波紋・泡・墨を描ける範囲（一辺 100m）をカメラの前方へ寄せる
        UpdateWaterWindow();

        // Result シーンから読めるように、現在の成績を GameSession へ写す。
        // score / hp はこのスクリプトのメンバなので、シーンを抜けると失われるため。
        GameSession::Get().SetScore(score);
        GameSession::Get().SetPlayerHp(hp, maxHp);

        // 敵の合計HPの集計、およびクリア判定
        totalEnemyHp = 0;
        totalEnemyMaxHp = 0;
        if (Chaso::Scene* scene = GetScene()) {
            for (auto& e : scene->GetEntities()) {
                if (e->GetTagInt("is_enemy", 0) == 1) {
                    // HP タグが未設定の敵は既定値 30（kDefaultEnemyHp）で初期化する
                    int ehp = e->GetTagInt("current_hp", -1);
                    int eMaxHp = e->GetTagInt("max_hp", -1);
                    if (ehp == -1) { ehp = kDefaultEnemyHp; e->SetTag("current_hp", kDefaultEnemyHp); }
                    if (eMaxHp == -1) { eMaxHp = kDefaultEnemyHp; e->SetTag("max_hp", kDefaultEnemyHp); }

                    totalEnemyHp += ehp;
                    totalEnemyMaxHp += eMaxHp;
                }
                // クリア表示はレールの終点到達で出す。
                // 以前は「敵の合計 HP が 0」で判定していたが、EnemyBaseScript は撃破時に
                // is_enemy を外すため、最後の 1 体が死んだ瞬間に totalEnemyMaxHp も 0 に
                // 落ちる。つまり totalEnemyMaxHp > 0 && totalEnemyHp <= 0 は一度も
                // 成立せず、この表示はこれまで一切出ていなかった。
                if (e->HasTag("rail_finished")) {
                    railFinished_ = true;
                }
            }
        }
        // プレイ中の状態が railFinished_ を見てクリア状態へ移る
        lifeFsm_.Update(*this, deltaTime);

        // 開始演出中は操作を受け付けない（浮上が終わって GAME START が出てから）
        if (introPlaying) return;

        // 武器切り替え（"WeaponPrev" で前の武器、"WeaponNext" で次の武器。3 種を循環）
        // 既定はホイール奥 / LB と ホイール手前 / RB。キー設定で変えられる
        if (GameInput::Triggered(GameInput::kWeaponPrev)) {
            weapons_.SelectPrevious();
            BumpStat("stat_weapon_switch");
        }
        if (GameInput::Triggered(GameInput::kWeaponNext)) {
            weapons_.SelectNext();
            BumpStat("stat_weapon_switch");
        }
        // 見せ用デモ（EffectsShowcaseDemo）が武器を指定しているときはそれを持つ（1:通常 / 2:拡散 / 3:重い弾）
        if (GetEntity()) {
            const int demoWeapon = GetEntity()->GetTagInt("demo_weapon", 0);
            if (demoWeapon >= 1) weapons_.Select(static_cast<std::size_t>(demoWeapon - 1));
            // いま持っている武器の番号を公開する（チュートリアルが HUD のその印を光らせる）
            for (std::size_t i = 0; i < weapons_.Count(); ++i) {
                if (weapons_.IsSelected(i)) GetEntity()->SetTag("hud_weapon_index", static_cast<int>(i));
            }
        }

        // === 視点操作（画面中央固定エイム） ===

        // 1. 基準の向きを拾う（演出が終わって最初に操作できるフレーム）
        if (!lookInitialized_) {
            if (auto* tr = GetComponent<Chaso::TransformComponent>()) {
                baseRotation_ = tr->rotation;
                lookInitialized_ = true;
                // 「自機の正面」を敵 AI へ知らせる（視点は ±maxYawDeg までしか振れないので、
                // この向きから大きく外れた敵は撃てない）。ShipEnemyScript が持ち場の基準に使う。
                // タグは int なので 1000 倍（ミリラジアン）で渡す。
                if (Chaso::Entity* selfEntity = GetEntity()) {
                    selfEntity->SetTag("base_yaw_mrad", TagCodec::ToMilli(baseRotation_.y));
                }
            }
        }

        // デッドゾーン計算用の定数（GetXInputThumbRX/RYは-32768～32767）
        constexpr float kMaxThumb = 32767.0f;

        // 2. コントローラー（右スティック）入力の取得
        //    スティック上（+Y）で見上げたいので、pitch（正で下向き）に合わせて反転する
        float stickX = input->GetXInputThumbRX() / kMaxThumb;
        float stickY = -input->GetXInputThumbRY() / kMaxThumb;
        if (std::abs(stickX) < deadzone) stickX = 0.0f;
        if (std::abs(stickY) < deadzone) stickY = 0.0f;

        // 3. マウス入力（移動量）の取得。エディタ操作中は視点に使わない
        const bool mouseForGame = IsMouseForGame(input);
        float deltaMouseX = mouseForGame ? static_cast<float>(input->GetMouseX()) : 0.0f;
        float deltaMouseY = mouseForGame ? static_cast<float>(input->GetMouseY()) : 0.0f;

        // 4. 視点オフセットの更新
        // 決着後に演出スクリプト（ClearAscendScript / DeathSinkScript）がカメラを動かしている間は
        // 向きを書かない（"result_transition_owner" タグが目印）
        const bool cameraOwnedByOutro = (GetEntity() && GetEntity()->GetTagInt("result_transition_owner", 0) == 1);
        if (!IsDead() && !cameraOwnedByOutro) {
            // プレイヤーが設定画面で変えた倍率・反転（シーンをまたいで保持される）
            const GameSettings& settings = GameSettings::Get();
            const float mouseGain = lookSensitivity * settings.MouseSensitivity();
            const float stickGain = controllerLookSpeed * settings.ControllerSensitivity() * deltaTime;

            // マウスは移動量そのもの（フレームレート非依存）、スティックは倒し続けるので deltaTime を掛ける
            float dYaw   = deltaMouseX * mouseGain + stickX * stickGain;
            float dPitch = deltaMouseY * mouseGain + stickY * stickGain;
            if (settings.InvertY()) dPitch = -dPitch;

            constexpr float kDegToRad = 3.14159265358979f / 180.0f;
            const float maxYaw   = maxYawDeg * kDegToRad;
            const float maxPitch = maxPitchDeg * kDegToRad;
            // 見せ用デモ（ClearRunDemo）が照準を動かしているときは、マウスの代わりにその向きへ寄せる
            //   demo_look = 1: demo_look_yaw/pitch_mrad（ワールドの角度）へ / 2: 正面（オフセット 0）へ
            const int demoLook = GetEntity() ? GetEntity()->GetTagInt("demo_look", 0) : 0;
            if (demoLook != 0) {
                float targetYaw = 0.0f, targetPitch = 0.0f;
                if (demoLook == 1) {
                    const float yawAbs = TagCodec::FromMilli(GetEntity()->GetTagInt("demo_look_yaw_mrad", 0));
                    const float pitchAbs = TagCodec::FromMilli(GetEntity()->GetTagInt("demo_look_pitch_mrad", 0));
                    targetYaw = std::remainder(yawAbs - baseRotation_.y, kTwoPi);
                    targetPitch = pitchAbs - baseRotation_.x;
                }
                // 人が狙うように、少し遅れて追いつく
                const float k = 1.0f - std::exp(-demoAimSharpness * deltaTime);
                dYaw = (targetYaw - lookYaw_) * k;
                dPitch = (targetPitch - lookPitch_) * k;
            }
            lookYaw_   = Chaso::Clamp(lookYaw_ + dYaw, -maxYaw, maxYaw);
            lookPitch_ = Chaso::Clamp(lookPitch_ + dPitch, -maxPitch, maxPitch);
            // 力尽きたあとは向きを書かない（DeathSinkScript が沈みながら見上げさせるため）
            ApplyLookToTransform();
        }

        // 5. レティクルは常に画面中央
        auto& ctx = Chaso::GetRenderContext();
        float screenW = kDesignW;
        float screenH = kDesignH;
        if (ctx.Ctx() && ctx.Ctx()->app) {
            screenW = static_cast<float>(ctx.Ctx()->app->width);
            screenH = static_cast<float>(ctx.Ctx()->app->height);
        }
        cursorPosition = { screenW * 0.5f, screenH * 0.5f };

        // 5.5 八腕ロックオン（押している間に照準でなぞった敵をマークし、離すと追尾弾）
        {
            const bool clearChartNow = (GetEntity() && GetEntity()->GetTagInt("clear_chart_playing", 0) == 1);
            // マウスの割り当て（中クリック）は、エディタでインスペクタを触っているときは無視する
            const bool lockPressed = GameInput::Pressed(GameInput::kLockOn) &&
                                     (mouseForGame || !GameInput::PressedByMouse(GameInput::kLockOn));
            UpdateLockOn(lockPressed && !clearChartNow, screenW, screenH);
        }

        // 6. 射撃とクールダウン処理
        //    クリアの海図が出ているあいだは撃たない（クリックは海図の早送りに使う）
        const bool clearChartPlaying = (GetEntity() && GetEntity()->GetTagInt("clear_chart_playing", 0) == 1);
        if (!IsDead() && !clearChartPlaying) {
            currentCooldown -= deltaTime;

            bool isFirePressed = false;
            // アクション "Fire"（既定は左クリック / 右トリガー）。マウスの割り当ては、
            // エディタ操作中のクリック、ポーズを閉じたクリックの残りでは撃たない
            if (mouseForGame && !suppressFireUntilRelease_) {
#if RC_ENABLE_IMGUI
                // ImGuiがマウスをキャプチャしていても、Viewport上なら射撃を許可する
                if (!ImGui::GetIO().WantCaptureMouse || input->IsViewportHovered() || input->IsCursorLocked()) {
                    isFirePressed = GameInput::PressedByMouse(GameInput::kFire);
                }
#else
                isFirePressed = GameInput::PressedByMouse(GameInput::kFire);
#endif
            }
            // キー・パッドの割り当て（トリガーはデッドゾーンの外側で半分を越えたら）
            if (!suppressFireUntilRelease_ && GameInput::PressedWithoutMouse(GameInput::kFire)) {
                isFirePressed = true;
            }
            // 見せ用デモ（ClearRunDemo）が照準を合わせたら撃つ
            if (GetEntity() && GetEntity()->GetTagInt("demo_fire", 0) == 1) {
                isFirePressed = true;
            }

            // 連射間隔は武器が決める（Heavy は 2 倍）
            if (isFirePressed && currentCooldown <= 0.0f) {
                currentCooldown = weapons_.Current().Cooldown(fireCooldown);
                if (counterTimer_ > 0.0f) currentCooldown *= counterFireRateScale; // 反撃中は速く撃てる
                FireBullet();
                BumpStat("stat_shots");
            }
        }

        // 7. 演出（反動とシェイク）の更新
        if (currentRecoil > 0.0f) {
            currentRecoil -= recoilMax * recoilRecoverySpeed * deltaTime;
            if (currentRecoil < 0.0f) currentRecoil = 0.0f;
        }

        if (currentCameraShake > 0.0f) {
            currentCameraShake -= shakeMax * shakeRecoverySpeed * deltaTime;
            if (currentCameraShake < 0.0f) currentCameraShake = 0.0f;
        }

        // シーン内の最初のカメラに、シェイク強度の範囲（±強度）のランダムなオフセットを適用
        if (Chaso::Scene* scene = GetScene()) {
            for (auto& e : scene->GetEntities()) {
                if (auto* cam = e->GetComponent<Chaso::CameraComponent>()) {
                    if (currentCameraShake > 0.0f) {
                        float sx = ((rand() % kShakeRandSteps) / kShakeRandHalf - 1.0f) * currentCameraShake;
                        float sy = ((rand() % kShakeRandSteps) / kShakeRandHalf - 1.0f) * currentCameraShake;
                        float sz = ((rand() % kShakeRandSteps) / kShakeRandHalf - 1.0f) * currentCameraShake;
                        cam->shakeOffset = {sx, sy, sz};
                    } else {
                        cam->shakeOffset = {0.0f, 0.0f, 0.0f};
                    }
                    break;
                }
            }
        }
    }

    /// @brief 波紋ハイトマップが覆う範囲（窓）の中心を、カメラの少し前に置く
    /// @details 窓は一辺 100m しかなく、以前は原点に固定されていたため、ステージを 50m 進むと
    ///          弾の着水の波紋や水面の墨が出なくなっていた。敵や着弾はほとんど前方なので、
    ///          中心をカメラの前方（水平方向）へ waterWindowLookAhead だけずらし、後ろは狭く・前は広く覆う。
    ///          カメラ位置と向きは前フレームのビュー行列から取る（1 フレーム遅れても窓の位置には影響が無い）。
    void UpdateWaterWindow() {
        const Chaso::Matrix4x4 viewInv = Inverse(Chaso::GetRenderContext().View());
        const float camX = viewInv.m[3][0];
        const float camZ = viewInv.m[3][2];
        // ビュー行列の逆行列の 3 行目がカメラの前方（行ベクトル規約）。水平成分だけ使う
        float fx = viewInv.m[2][0];
        float fz = viewInv.m[2][2];
        const float len = std::sqrt(fx * fx + fz * fz);
        if (len > kDirEpsilon) {
            fx /= len;
            fz /= len;
        } else {
            fx = 0.0f;
            fz = 0.0f; // 真下・真上を向いているときは前方が決まらないので、カメラの真下を中心にする
        }
        Chaso::SetInteractiveWaterCenter(camX + fx * waterWindowLookAhead, camZ + fz * waterWindowLookAhead);
    }

    /// @brief 現在の武器で弾を発射する（画面中央のレティクルからのレイ方向へ）
    /// @details 発射数・狙いの散らし・弾の大きさ・弾種は武器（IWeapon）が決める。
    ///          1 発ごとの生成は SpawnPlayerBullet に任せる。発射時に反動・カメラシェイクも加える。
    void FireBullet() {
        auto& ctx = Chaso::GetRenderContext();
        float screenW = kDesignW;
        float screenH = kDesignH;
        if (ctx.Ctx() && ctx.Ctx()->app) {
            screenW = static_cast<float>(ctx.Ctx()->app->width);
            screenH = static_cast<float>(ctx.Ctx()->app->height);
        }

        const IWeapon& weapon = weapons_.Current();
        const int numBullets = weapon.ShotCount();
        // 直前回避のあとの反撃中はダメージを足す
        const int damageBonus = (counterTimer_ > 0.0f) ? counterDamageBonus : 0;

        for (int i = 0; i < numBullets; ++i) {
            // 武器ごとの狙い（拡散弾は左右に散らす）
            Chaso::Vector2 targetPos = weapon.AimPoint(cursorPosition, i);

            // 狙うスクリーン座標からカメラのレイを求める
            Chaso::Ray ray = Chaso::CameraMath::ScreenPointToRay(
                targetPos,
                {screenW, screenH},
                ctx.View(),
                ctx.Proj()
            );
            SpawnPlayerBullet(ray.origin, ray.direction, bulletSpeed, weapon.BulletScale(), weapon.BulletTypeTag(),
                              damageBonus, 0, bulletLifetime, kInkBulletColor);
        }

        // 発射の演出（レティクルの反動とカメラシェイク）を最大値から始める
        currentRecoil = recoilMax;
        currentCameraShake = shakeMax;
    }

    /// @brief 墨の弾の色（WaterBullet の InkColor と同じ）
    static constexpr Chaso::Vector4 kInkBulletColor = { 0.03f, 0.028f, 0.042f, 1.0f };
    /// @brief 追尾弾（八腕ロックオン・弾き返し）の色。普通の弾と見分けられるよう紫を帯びさせる
    static constexpr Chaso::Vector4 kHomingBulletColor = { 0.22f, 0.05f, 0.32f, 1.0f };

    /// @brief 自機の弾を 1 発出す（通常の射撃・八腕ロックオン・弾き返しで共通）
    /// @param origin      出す位置（ワールド座標）
    /// @param dir         飛ぶ向き（正規化されていなくてよい）
    /// @param speed       初速（m/s）
    /// @param scale       見た目の大きさ（Transform の scale）
    /// @param bulletType  弾種（0:通常 / 1:拡散 / 2:重い弾。ダメージ・重力は WaterBullet が決める）
    /// @param damageBonus 追加ダメージ
    /// @param homing      追尾する敵の GUID（0 なら追尾しない）
    /// @param lifetime    寿命（秒）
    /// @param color       弾の色
    /// @details 弾は Object Pool（EntityPool）から取り出す（非アクティブな "PlayerBullet" を
    ///          再利用し、無ければ新規作成）。取り出した弾はその場でアクティブになるので、
    ///          同じフレームに何発出しても同じ弾を二重に取ることはない。
    ///          速度・寿命・方向・弾種・追尾先はタグで WaterBullet に渡す（再利用で前の値が残らないよう毎回すべて書く）。
    void SpawnPlayerBullet(const Chaso::Vector3& origin, const Chaso::Vector3& dir, float speed, float scale,
                           int bulletType, int damageBonus, uint64_t homing, float lifetime,
                           const Chaso::Vector4& color) {
        Chaso::Scene* scene = GetScene();
        if (!scene) return;

        // 弾エンティティをプールから取り出す（再利用なら reused タグ付き、無ければ新規作成）
        EntityPool::Lease lease = bulletPool_.Acquire(*scene);
        std::shared_ptr<Chaso::Entity> bullet = lease.entity;
        const bool isNew = lease.isNew;
        if (!bullet) return;

        auto* tr = bullet->GetComponent<Chaso::TransformComponent>();
        if (!tr) tr = &bullet->AddComponent<Chaso::TransformComponent>();
        tr->position = origin;
        bullet->SetParentGuid(GetBulletsFolder(scene));
        tr->scale = { scale, scale, scale };

        // メッシュの追加（描画用）
        auto* pm = bullet->GetComponent<Chaso::PrimitiveMeshComponent>();
        if (!pm) {
            pm = &bullet->AddComponent<Chaso::PrimitiveMeshComponent>();
            pm->type = Chaso::PrimitiveType::Sphere;
            pm->meshHandle = Chaso::GenerateSphere(1.0f);
        }
        // 墨の弾（T-24）。通常の描画（不透明・ライティングあり）で墨色に塗る。敵のタコの墨玉と同じ描き方。
        // 以前の水の質感（PrimitiveDrawStyle::Water）では、水球シェーダーが青い発光と空の映り込みを
        // 足すため、暗い色を渡しても青いガラス玉に見えて墨にならなかった
        pm->drawStyle = Chaso::PrimitiveDrawStyle::Default;
        // コンポーネント側の色も塗る（新しく作った弾は InitDynamicEntityRuntime が pm->color で
        // マテリアルを上書きするため、マテリアルだけ塗っても白に戻る）
        pm->color = color;
        if (pm->meshHandle >= 0) {
            if (auto* mat = Chaso::GetPrimitiveMeshMaterialPtr(pm->meshHandle)) {
                mat->color = pm->color;
            }
        }

        // 弾のパラメータをタグで WaterBullet に渡す（タグは int のみなので方向は 1000 倍、速度・寿命は 10 倍）
        const float len = std::sqrt(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
        const Chaso::Vector3 d = (len > kDirEpsilon) ? Chaso::Vector3{ dir.x / len, dir.y / len, dir.z / len }
                                            : Chaso::Vector3{ 0.0f, 0.0f, 1.0f };
        bullet->SetTag("dir_x", TagCodec::ToMilli(d.x));
        bullet->SetTag("dir_y", TagCodec::ToMilli(d.y));
        bullet->SetTag("dir_z", TagCodec::ToMilli(d.z));
        bullet->SetTag("bullet_speed", TagCodec::ToDeci(speed));
        bullet->SetTag("bullet_lifetime", TagCodec::ToDeci(lifetime));
        bullet->SetTag("bullet_type", bulletType);
        bullet->SetTag("damage_bonus", damageBonus);
        PlayerActions::SetHomingTarget(*bullet, homing);

        // WaterBullet スクリプトを付け（未付与時のみ）、シーン情報を渡す
        auto* nsc = bullet->GetComponent<Chaso::NativeScriptComponent>();
        if (!nsc) {
            nsc = &bullet->AddComponent<Chaso::NativeScriptComponent>();
            nsc->AddScript("WaterBullet");
        }
        nsc->SetScene(scene);
        if (GetSceneContext()) nsc->SetSceneContext(GetSceneContext());

        // 新規作成した弾はランタイム初期化、再利用した弾はメッシュ位置だけ即時同期する
        if (isNew) {
            scene->InitDynamicEntityRuntime(*bullet);
        } else {
            // PrimitiveMeshのTransformを即座に同期（チラつき防止）
            if (pm && pm->meshHandle >= 0) {
                if (auto* pmTr = Chaso::GetPrimitiveMeshTransformPtr(pm->meshHandle)) {
                    pmTr->translation = tr->position;
                }
            }
        }
    }

    /// @brief カーソルロック・墨・露出オフセットを元に戻し、HUD フォントを解放する
    void OnDestroy() override {
        // Result などカーソルで操作するシーンへ移るので、ロックと非表示を必ず戻す
        if (auto* input = Chaso::Input::GetInstance()) {
            input->SetCursorLocked(false);
        }
        // 墨はポストエフェクトに残るので、シーンを抜けるときに必ず剥がす
        ink.Clear(Chaso::GetRenderContext().GetPostProcess());
        // バリアもポストエフェクトに残るので外す
        if (auto* pp = Chaso::GetRenderContext().GetPostProcess()) {
            pp->SetInkBarrier(0.0f, kBarrierFrontFull, 0.0f);
            pp->RemoveEffect(Chaso::PostEffectType::InkBarrier);
        }
        // 露出のオフセットも PostProcess に残るので戻す（自分で積んだ ColorGrade も外れる）
        waterFlash_.Clear(Chaso::GetRenderContext().GetPostProcess());
        // 波紋ハイトマップの窓は全シーン共通なので、原点中心（タイトルなどが前提にしている位置）へ戻す
        Chaso::SetInteractiveWaterCenter(0.0f, 0.0f);
        if (scoreFont_ >= 0) { Chaso::UnloadFont(scoreFont_); scoreFont_ = -1; }
        if (gameOverFont_ >= 0) { Chaso::UnloadFont(gameOverFont_); gameOverFont_ = -1; }
    }

    /// @brief ポストプロセスの後に描く HUD テキスト（水中の歪み・ビネットが乗らないように）
    /// @details 何を描くか（スコア / クリア / GAME OVER）は今の生死の状態が決める。
    void OnOverlayRender() override {
        if (GetEntity() && GetEntity()->GetTagInt("intro_playing", 0) == 1) return;
        // クリアの海図（ClearAscendScript）が出ているあいだは、STAGE CLEAR の文字もスコアも海図に任せる
        if (GetEntity() && GetEntity()->GetTagInt("clear_chart_playing", 0) == 1) return;

        // PauseMenu と同じ 1280x720 基準レイアウト（レターボックス分をオフセット）
        const HudLayout layout = MakeHudLayout();
        DrawLifeOverlayText(layout);
        if (!IsDead()) DrawInkCloakText(layout);
    }

    /// @brief レティクル・武器表示・HP ゲージ・敵の頭上 HP バー・ゲームオーバー／クリア／被弾のオーバーレイを 2D 描画する
    void OnRender() override {
        // 開始演出（深海からの浮上）中は HUD を出さない
        if (GetEntity() && GetEntity()->GetTagInt("intro_playing", 0) == 1) return;
        // クリアの海図（ClearAscendScript）が出ているあいだは照準・HP・緑の帯を出さない
        if (GetEntity() && GetEntity()->GetTagInt("clear_chart_playing", 0) == 1) return;

        // Primitive 2D描画を用いてレティクルを描画する（直前回避のあとの反撃中は金色）
        const Chaso::Vector4 counterColor = HudStyle::kCounterColor;
        Chaso::DrawCircle(cursorPosition, reticleSize + currentRecoil,
                       (counterTimer_ > 0.0f) ? counterColor : reticleColor, Chaso::kFill, HudStyle::kFeather);

        // 中心点を描画（見やすくするため黒の四角形）
        Chaso::DrawBox({cursorPosition.x - HudStyle::kReticleDotHalf, cursorPosition.y - HudStyle::kReticleDotHalf},
                    {cursorPosition.x + HudStyle::kReticleDotHalf, cursorPosition.y + HudStyle::kReticleDotHalf},
                    HudStyle::kReticleDotColor);

        auto& ctx = Chaso::GetRenderContext();
        float screenW = kDesignW;
        float screenH = kDesignH;
        if (ctx.Ctx() && ctx.Ctx()->app) {
            screenW = static_cast<float>(ctx.Ctx()->app->width);
            screenH = static_cast<float>(ctx.Ctx()->app->height);
        }

        // 武器表示（左下に Normal / Spread / Heavy の 3 マス。選択中だけ濃く表示。色は武器が持つ）
        // 置き場所は PlayerHud（チュートリアルも同じ場所を指し示す）
        for (std::size_t i = 0; i < weapons_.Count(); ++i) {
            const PlayerHud::Rect r = PlayerHud::WeaponSlot(static_cast<int>(i), screenH);
            const float alpha = weapons_.IsSelected(i) ? HudStyle::kWeaponAlphaSelected : HudStyle::kWeaponAlphaIdle;
            Chaso::DrawBox({r.x0, r.y0}, {r.x1, r.y1}, weapons_.At(i).HudColor(alpha));
        }

        // 墨隠れのゲージ（武器表示の右。溜まると明るい紫になり、使えることが分かる）
        {
            const PlayerHud::Rect cg = PlayerHud::CloakGauge(static_cast<int>(weapons_.Count()), screenH);
            const float gX = cg.x0;
            const float gW = cg.x1 - cg.x0;
            const float gY = cg.y0;
            const float gH = cg.y1 - cg.y0;
            const float ready = (cloakCooldown > 0.0f)
                ? Chaso::Clamp(1.0f - cloakCooldownTimer_ / cloakCooldown, 0.0f, 1.0f) : 1.0f;
            const Chaso::Vector4 fill = (ready >= 1.0f) ? HudStyle::kCloakReadyColor : HudStyle::kCloakChargeColor;
            Chaso::DrawBox({ gX, gY }, { gX + gW, gY + gH }, HudStyle::kCloakBackColor);
            Chaso::DrawBox({ gX, gY }, { gX + gW * ready, gY + gH }, fill);
            Chaso::DrawBox({ gX, gY }, { gX + gW, gY + gH }, HudStyle::kCloakFrameColor, Chaso::kWire);
            // 反撃ボーナスの残り（ゲージの上に金の細い帯）
            if (counterTimer_ > 0.0f && counterDuration > 0.0f) {
                const float c = Chaso::Clamp(counterTimer_ / counterDuration, 0.0f, 1.0f);
                Chaso::DrawBox({ gX, gY - HudStyle::kCounterBandTop }, { gX + gW * c, gY - HudStyle::kCounterBandBottom },
                            counterColor);
            }
            // 潜航の再使用（墨隠れのゲージの下に細い水色の帯）
            const float diveReady = (diveCooldown > 0.0f)
                ? Chaso::Clamp(1.0f - diveCooldownTimer_ / diveCooldown, 0.0f, 1.0f) : 1.0f;
            Chaso::DrawBox({ gX, gY + gH + HudStyle::kDiveBandTop }, { gX + gW * diveReady, gY + gH + HudStyle::kDiveBandBottom },
                        (diveReady >= 1.0f) ? HudStyle::kDiveReadyColor : HudStyle::kDiveChargeColor);
        }

        // === プレイヤーの HP ゲージ ===
        // 武器表示の下。元のゲージより長く・太くして読みやすくする
        const PlayerHud::Rect hpRect = PlayerHud::HpBar(screenH);
        const float barX = hpRect.x0;
        const float barW = hpRect.x1 - hpRect.x0;
        const float barH = hpRect.y1 - hpRect.y0;
        const float barY = hpRect.y0;

        // 無敵中は 0.1 秒ごとに表示／非表示を切り替えて点滅させる
        bool drawPlayerUI = true;
        if (invincibleTimer > 0.0f) {
            if (static_cast<int>(invincibleTimer * HudStyle::kBlinkRate) % 2 == 0) {
                drawPlayerUI = false;
            }
        }

        if (drawPlayerUI) {
            // 背景
            Chaso::DrawBox({ barX, barY }, { barX + barW, barY + barH }, HudStyle::kHpBackColor);

            // 残り HP（HP 割合で緑→赤に変化し、幅も割合に比例）
            float hpRatio = (maxHp > 0) ? static_cast<float>((std::max)(hp, 0)) / static_cast<float>(maxHp) : 0.0f;
            Chaso::Vector4 hpColor = { 1.0f - hpRatio, hpRatio, HudStyle::kHpBlue, HudStyle::kHpAlpha };
            Chaso::DrawBox({ barX, barY }, { barX + barW * hpRatio, barY + barH }, hpColor);

            // 枠線
            Chaso::DrawBox({ barX, barY }, { barX + barW, barY + barH }, HudStyle::kHpFrameColor, Chaso::kWire);
        }

        // === 墨ゲージ（HP ゲージの右）。満タンになると金色に脈打つ ===
        {
            const PlayerHud::Rect ig = PlayerHud::InkGauge(screenH);
            const float gX = ig.x0;
            const float gW = ig.x1 - ig.x0;
            const float ratio = Chaso::Clamp(inkGauge_ / kInkGaugeMax, 0.0f, 1.0f);
            const bool full = (ratio >= 1.0f);
            const float pulse = 0.5f + 0.5f * std::sin(static_cast<float>(Chaso::Time::Get().GameTime()) * HudStyle::kInkPulseFreq);
            constexpr Chaso::Vector4 kFull = HudStyle::kInkFullColor;
            const Chaso::Vector4 fill = full ? Chaso::Vector4{ kFull.x, kFull.y + HudStyle::kInkPulseGreen * pulse, kFull.z, kFull.w }
                                          : HudStyle::kInkChargeColor;
            Chaso::DrawBox({ gX, barY }, { gX + gW, barY + barH }, HudStyle::kInkBackColor);
            Chaso::DrawBox({ gX, barY }, { gX + gW * ratio, barY + barH }, fill);
            Chaso::DrawBox({ gX, barY }, { gX + gW, barY + barH },
                        { 1.0f, 1.0f, 1.0f, full ? HudStyle::kInkFrameAlphaFull : HudStyle::kInkFrameAlpha }, Chaso::kWire);
        }

        // === 八腕ロックオン：押している間は照準のまわりに範囲の輪、マークした敵に絞り込むマーカー ===
        if (lockHeld_ || !locks_.empty()) {
            const float s = (std::min)(screenW / kDesignW, screenH / kDesignH);
            const Chaso::Vector4 lockColor = HudStyle::kLockColor;
            if (lockHeld_) {
                Chaso::DrawCircle(cursorPosition, lockRadiusPx * s, { lockColor.x, lockColor.y, lockColor.z, HudStyle::kLockRangeAlpha },
                               Chaso::kWire, HudStyle::kFeather);
            }
            if (Chaso::Scene* scene = GetScene()) {
                for (const auto& l : locks_) {
                    auto e = scene->FindEntityByGuid(l.guid);
                    if (!IsLiveEnemy(e.get())) continue;
                    Chaso::Vector3 p{};
                    if (!EnemyAimPoint(*e, p)) continue;
                    const Chaso::Vector3 sp = Chaso::CameraMath::WorldToScreenPoint(p, { screenW, screenH }, ctx.View(), ctx.Proj());
                    // マークした瞬間は大きな輪で、0.15 秒で絞り込む
                    const float k = Chaso::Clamp(l.age / HudStyle::kMarkerShrinkTime, 0.0f, 1.0f);
                    const float r = (HudStyle::kMarkerRadius + HudStyle::kMarkerExtraRadius * (1.0f - k)) * s;
                    Chaso::DrawRing({ sp.x, sp.y }, r, HudStyle::kMarkerThickness * s, lockColor, HudStyle::kMarkerFeather);
                    Chaso::DrawCircle({ sp.x, sp.y }, HudStyle::kMarkerDotRadius * s, lockColor, Chaso::kFill, HudStyle::kFeather);
                }
            }
        }

        // === 敵ごとの個別HPバーを頭上に描画 ===
        if (Chaso::Scene* scene = GetScene()) {
            Chaso::Matrix4x4 viewProj = Multiply(ctx.View(), ctx.Proj());
            for (auto& e : scene->GetEntities()) {
                if (e->GetTagInt("is_enemy", 0) == 1) {
                    int ehp = e->GetTagInt("current_hp", kDefaultEnemyHp);
                    int eMaxHp = e->GetTagInt("max_hp", kDefaultEnemyHp);
                    if (ehp <= 0 || eMaxHp <= 0) continue;

                    auto* tr = e->GetComponent<Chaso::TransformComponent>();
                    if (!tr) continue;

                    // 頭の少し上を計算
                    Chaso::Vector3 headPos = tr->position;
                    headPos.y += HudStyle::kEnemyBarHeadOffset;

                    // クリップ空間の w（視点からの奥行き）を求め、カメラの背後（ほぼ 0 以下）なら描かない
                    float w = headPos.x * viewProj.m[0][3] + headPos.y * viewProj.m[1][3] +
                              headPos.z * viewProj.m[2][3] + 1.0f * viewProj.m[3][3];
                    if (w < kMinClipW) continue;

                    // 地形（岩など）による遮蔽チェック
                    Chaso::Vector3 cameraPos = { 0, 0, 0 };
                    if (auto* myTr = GetComponent<Chaso::TransformComponent>()) {
                        cameraPos = myTr->position;
                    }
                    if (RaycastTerrain(scene, cameraPos, headPos)) {
                        continue; // 岩に隠れている場合はHPバーを描画しない
                    }

                    // スクリーン座標へ変換
                    Chaso::Vector3 screenPos = Chaso::CameraMath::WorldToScreenPoint(
                        headPos, {screenW, screenH}, ctx.View(), ctx.Proj());

                    // 画面外に飛ばないようにクランプ（画面端で見えるようにする）
                    screenPos.x = Chaso::Clamp(screenPos.x, HudStyle::kEnemyBarScreenMargin, screenW - HudStyle::kEnemyBarScreenMargin);
                    screenPos.y = Chaso::Clamp(screenPos.y, HudStyle::kEnemyBarScreenMargin, screenH - HudStyle::kEnemyBarScreenMargin);

                    // 頭上の HP バー（背景・残量・枠線）を描画
                    float eBarW = HudStyle::kEnemyBarW;
                    float eBarH = HudStyle::kEnemyBarH;
                    float eBarX = screenPos.x - eBarW * 0.5f;
                    float eBarY = screenPos.y;

                    Chaso::DrawBox({ eBarX, eBarY }, { eBarX + eBarW, eBarY + eBarH }, HudStyle::kHpBackColor);

                    float eHpRatio = static_cast<float>(ehp) / static_cast<float>(eMaxHp);
                    Chaso::DrawBox({ eBarX, eBarY }, { eBarX + eBarW * eHpRatio, eBarY + eBarH }, HudStyle::kEnemyBarFillColor);

                    Chaso::DrawBox({ eBarX, eBarY }, { eBarX + eBarW, eBarY + eBarH }, HudStyle::kEnemyBarFrameColor, Chaso::kWire);
                }
            }
        }

        // === ゲームオーバー（赤帯）／クリア（緑帯）／被弾直後（無敵残り時間に比例した赤い全画面フラッシュ）のオーバーレイ ===
        // どれを描くかは今の生死の状態が決める
        DrawLifeScreenBand(screenW, screenH);

        DrawInkCloakFx(screenW, screenH);
    }

    /// @brief 直前回避の広がる輪を描く（バリア本体はポストエフェクト InkBarrier。UpdateInkBarrierFx が動かす）
    /// @param screenW 画面の幅（ピクセル）
    /// @param screenH 画面の高さ（ピクセル）
    void DrawInkCloakFx(float screenW, float screenH) const {
        if (justFxTimer_ > 0.0f) {
            // 照準から金の輪が広がる（直前回避が決まった合図）
            const float p = 1.0f - Chaso::Clamp(justFxTimer_ / kJustFxDuration, 0.0f, 1.0f);
            const float r = HudStyle::kJustRingStart + p * (std::min)(screenW, screenH) * HudStyle::kJustRingGrow;
            const float alpha = (1.0f - p) * HudStyle::kJustRingAlpha;
            constexpr Chaso::Vector3 kOuter = HudStyle::kJustRingRgb;
            constexpr Chaso::Vector3 kInner = HudStyle::kJustInnerRgb;
            Chaso::DrawCircle(cursorPosition, r, { kOuter.x, kOuter.y, kOuter.z, alpha }, Chaso::kWire, HudStyle::kFeather);
            Chaso::DrawCircle(cursorPosition, r * HudStyle::kJustInnerRatio,
                           { kInner.x, kInner.y, kInner.z, alpha * HudStyle::kJustInnerAlpha }, Chaso::kWire, HudStyle::kFeather);
        }
    }

    /// @brief 直前回避の文字（照準の上に「見切り」）と、反撃中の倍率表示（スコアの下）を描く
    /// @param layout HUD の配置
    void DrawInkCloakText(const HudLayout& layout) const {
        // 行動の文字（見切り・弾き返し・N 連ロック・大墨・潜航回避）。照準の上に出て、浮かびながら消える
        if (popupTimer_ > 0.0f && !popupText_.empty()) {
            const float p = 1.0f - Chaso::Clamp(popupTimer_ / kPopupDuration, 0.0f, 1.0f);
            Chaso::Vector4 c = popupColor_;
            c.w *= 1.0f - p * p;
            layout.DrawShadowedText(scoreFont_, popupText_, kDesignW * 0.5f,
                                    kDesignH * 0.5f - HudText::kPopupOffsetY - p * HudText::kPopupRise,
                                    c, Chaso::TextAlign::Center);
        }
        // ロックオン中は照準の下にマーク数
        if (lockHeld_) {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "LOCK %d / %d", static_cast<int>(locks_.size()), kMaxLocks);
            layout.DrawShadowedText(scoreFont_, buf, kDesignW * 0.5f, kDesignH * 0.5f + HudText::kLockCountOffsetY,
                                    PopupColor::kLock, Chaso::TextAlign::Center);
        }
        // 墨ゲージが満タンなら大墨のボタンを小さく出す（墨ゲージのすぐ上。ゲージに重ねない）
        // ゲージは OnRender が画面のピクセルで描いている（PlayerHud::InkGauge）ので、ここもピクセルで合わせる
        if (inkGauge_ >= kInkGaugeMax && scoreFont_ >= 0) {
            const float screenH = kDesignH * layout.s + layout.oy * 2.0f;
            const PlayerHud::Rect ig = PlayerHud::InkGauge(screenH);
            const float scale = layout.fs * kBombLabelScale;
            const float lineH = Chaso::GetFontLineHeight(scoreFont_, scale);
            const float x = ig.x0;
            const float y = ig.y0 - lineH - HudText::kBombLabelGap;
            const std::string text = "大墨  " + GameInput::BindingsText(GameInput::kInkBomb, true);
            Chaso::DrawString(scoreFont_, text, { x + HudText::kBombLabelShadow, y + HudText::kBombLabelShadow },
                              HudLayout::kShadowColor, scale, Chaso::TextAlign::Left);
            Chaso::DrawString(scoreFont_, text, { x, y }, HudText::kBombLabelColor, scale, Chaso::TextAlign::Left);
        }
        if (counterTimer_ > 0.0f) {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "反撃　SCORE ×%d", counterScoreMultiplier);
            layout.DrawShadowedText(scoreFont_, buf, HudText::kScoreX, HudText::kCounterY, HudStyle::kCounterColor,
                                    Chaso::TextAlign::Left);
        }
    }

public:
    /// @brief ダメージを受ける（実際の処理は今の生死の状態に任せる）
    /// @param damage 減らす HP 量
    /// @note 生きている状態なら HP を減らし、無敵時間とカメラシェイクを開始する。
    ///       無敵時間中・死亡済み・見せ用デモ中は何もしない。HP が 0 以下になると死亡状態へ移り "game_over" タグを立てる
    void TakeDamage(int damage);

    /// @brief 状態表示と、視点・レティクル・武器・HP・水中演出・墨・画面水滴の調整／テスト UI を Inspector に出す
    void OnImGui() override {
#if RC_ENABLE_IMGUI
        // スコア / GAME OVER は OnOverlayRender でゲーム画面内に描く（ここは Inspector 専用）
        ImGui::Text("Score: %06d", score);
        ImGui::Text("Reticle Pos: (%.1f, %.1f)", cursorPosition.x, cursorPosition.y);
        {
            constexpr float kRadToDeg = 180.0f / 3.14159265358979f;
            ImGui::Text("Look: yaw %.1f deg / pitch %.1f deg", lookYaw_ * kRadToDeg, lookPitch_ * kRadToDeg);
            Chaso::Input* in = Chaso::Input::GetInstance();
            const bool locked = in && in->IsCursorLocked();
            ImGui::Text("Cursor: %s  (ESC: pause menu releases it)", locked ? "LOCKED" : "free");
            if (ImGui::SmallButton("Reset Look")) {
                lookYaw_ = 0.0f;
                lookPitch_ = 0.0f;
            }
        }

        ImGui::Separator();
        ImGui::Text("Look Settings (base values; player multipliers live in GameSettings)");
        ImGui::DragFloat("Look Sensitivity (rad/count)", &lookSensitivity, 0.0001f, 0.0001f, 0.02f, "%.4f");
        ImGui::DragFloat("Controller Look Speed (rad/s)", &controllerLookSpeed, 0.1f, 0.1f, 10.0f);
        ImGui::SliderFloat("Deadzone", &deadzone, 0.0f, 1.0f);
        ImGui::Checkbox("Lock Cursor", &lockCursor);
        {
            GameSettings& gs = GameSettings::Get();
            // GameSettings の値は private なので、ローカルに写して編集し、変わったら書き戻す
            float mouseSens = gs.MouseSensitivity();
            float stickSens = gs.ControllerSensitivity();
            bool invertY = gs.InvertY();
            if (ImGui::SliderFloat("Player Mouse Sens. (x)", &mouseSens, GameSettings::kSensitivityMin, GameSettings::kSensitivityMax)) gs.SetMouseSensitivity(mouseSens);
            if (ImGui::SliderFloat("Player Stick Sens. (x)", &stickSens, GameSettings::kSensitivityMin, GameSettings::kSensitivityMax)) gs.SetControllerSensitivity(stickSens);
            if (ImGui::Checkbox("Player Invert Y", &invertY)) gs.SetInvertY(invertY);
        }
        ImGui::DragFloat("Max Yaw (deg)", &maxYawDeg, 1.0f, 0.0f, 180.0f);
        ImGui::DragFloat("Max Pitch (deg)", &maxPitchDeg, 1.0f, 0.0f, 89.0f);

        ImGui::Separator();
        ImGui::Text("Reticle Settings");
        ImGui::ColorEdit4("Color", &reticleColor.x);
        ImGui::DragFloat("Size", &reticleSize, 0.5f, 1.0f, 100.0f);

        ImGui::Separator();
        ImGui::Text("Weapon Settings");
        ImGui::DragFloat("Fire Cooldown", &fireCooldown, 0.05f, 0.05f, 5.0f);
        ImGui::DragFloat("Bullet Speed", &bulletSpeed, 1.0f, 10.0f, 200.0f);
        ImGui::DragFloat("Bullet Lifetime", &bulletLifetime, 0.1f, 0.5f, 10.0f);

        ImGui::Separator();
        ImGui::Text("Player Stats");
        ImGui::DragInt("HP", &hp, 1, 0, maxHp);
        ImGui::DragFloat("Water Window LookAhead (m)", &waterWindowLookAhead, 0.5f, 0.0f, 45.0f);
        ImGui::DragFloat("Damage HitStop (s)", &damageHitStop, 0.01f, 0.0f, 0.5f);
        ImGui::DragFloat("Death HitStop (s)", &deathHitStop, 0.01f, 0.0f, 1.0f);
        ImGui::Text("Score: %d", score);

        ImGui::Separator();
        ImGui::Text("Ink Cloak (墨隠れ)  just: %d  cloak %.2f  cooldown %.2f  counter %.2f",
                    justCount_, cloakTimer_, cloakCooldownTimer_, counterTimer_);
        ImGui::DragFloat("Cloak Duration (s)", &cloakDuration, 0.01f, 0.05f, 2.0f);
        ImGui::DragFloat("Just Window (s)", &cloakJustWindow, 0.01f, 0.0f, 1.0f);
        ImGui::DragFloat("Cloak Cooldown (s)", &cloakCooldown, 0.05f, 0.0f, 10.0f);
        ImGui::DragFloat("Just Slow Scale", &justSlowScale, 0.01f, 0.05f, 1.0f);
        ImGui::DragFloat("Just Slow (s)", &justSlowSeconds, 0.05f, 0.0f, 3.0f);
        ImGui::DragFloat("Just Slow Recover (s)", &justSlowRecover, 0.05f, 0.0f, 3.0f);
        ImGui::DragFloat("Counter Duration (s)", &counterDuration, 0.1f, 0.0f, 10.0f);
        ImGui::DragInt("Counter Damage Bonus", &counterDamageBonus, 1, 0, 10);
        ImGui::DragFloat("Counter Fire Rate x", &counterFireRateScale, 0.05f, 0.1f, 1.0f);
        ImGui::DragInt("Counter Score x", &counterScoreMultiplier, 1, 1, 10);
        ImGui::DragInt("Just Score Bonus", &justScoreBonus, 10, 0, 5000);
        ImGui::SliderFloat("Barrier Strength", &barrierStrength, 0.0f, 1.0f);
        if (ImGui::Button("Test Cloak (墨隠れを出す)")) StartInkCloak();
        ImGui::SameLine();
        if (ImGui::Button("Test Just Cloak (直前回避を出す)")) {
            StartInkCloak();
            OnAttackWhileCloaked();
        }

        ImGui::Separator();
        ImGui::Text("Ink Gauge (墨ゲージ)  %.0f / %.0f", inkGauge_, kInkGaugeMax);
        ImGui::DragFloat("Gauge Passive (/s)", &gaugePassiveRate, 0.1f, 0.0f, 20.0f);
        ImGui::DragFloat("Gauge On Just", &gaugeOnJust, 1.0f, 0.0f, 100.0f);
        ImGui::DragFloat("Gauge On Deflect", &gaugeOnDeflect, 1.0f, 0.0f, 100.0f);
        ImGui::DragFloat("Gauge On Dive Dodge", &gaugeOnDiveDodge, 1.0f, 0.0f, 100.0f);
        ImGui::DragFloat("Gauge Per Lock", &gaugePerLock, 0.5f, 0.0f, 50.0f);
        if (ImGui::Button("Fill Gauge (墨ゲージを満タンに)")) inkGauge_ = kInkGaugeMax;

        ImGui::Separator();
        ImGui::Text("Lock-On (八腕ロックオン)  locks %d / %d", static_cast<int>(locks_.size()), kMaxLocks);
        ImGui::DragFloat("Lock Radius (px @720p)", &lockRadiusPx, 1.0f, 10.0f, 400.0f);
        ImGui::DragFloat("Lock Shot Speed", &lockShotSpeed, 0.5f, 5.0f, 80.0f);
        ImGui::DragFloat("Lock Shot Spread", &lockShotSpread, 0.01f, 0.0f, 2.0f);
        ImGui::DragInt("Lock Shot Damage Bonus", &lockShotDamageBonus, 1, 0, 20);
        ImGui::DragInt("Lock Bonus Per Pair", &lockBonusPerPair, 1, 0, 500);

        ImGui::Separator();
        ImGui::Text("Deflect (弾き返し)  count %d", deflectCount_);
        ImGui::DragInt("Deflect Damage Bonus", &deflectDamageBonus, 1, 0, 20);
        ImGui::DragFloat("Deflect Shot Speed", &deflectShotSpeed, 0.5f, 5.0f, 80.0f);
        ImGui::DragInt("Deflect Score", &deflectScore, 5, 0, 1000);

        ImGui::Separator();
        ImGui::Text("Ink Bomb (大墨)");
        ImGui::DragInt("Bomb Damage", &bombDamage, 1, 0, 100);
        ImGui::DragFloat("Bomb Radius (m)", &bombRadius, 1.0f, 5.0f, 300.0f);
        ImGui::DragFloat("Bomb Invincible (s)", &bombInvincible, 0.05f, 0.0f, 5.0f);
        ImGui::DragInt("Bomb Score / Hit", &bombScorePerHit, 10, 0, 2000);
        if (ImGui::Button("Test Bomb (大墨を撃つ)")) FireInkBomb();

        ImGui::Separator();
        ImGui::Text("Dive (潜航)  %s  cooldown %.2f", IsDiving() ? "diving" : "-", diveCooldownTimer_);
        ImGui::DragFloat("Dive Depth (m)", &diveDepth, 0.05f, 0.2f, 6.0f);
        ImGui::DragFloat("Dive Down (s)", &diveDownTime, 0.01f, 0.02f, 1.0f);
        ImGui::DragFloat("Dive Hold (s)", &diveHoldTime, 0.01f, 0.0f, 2.0f);
        ImGui::DragFloat("Dive Up (s)", &diveUpTime, 0.01f, 0.02f, 1.0f);
        ImGui::DragFloat("Dive Cooldown (s)", &diveCooldown, 0.05f, 0.0f, 10.0f);
        if (ImGui::Button("Test Dive (潜航する)") && !IsDiving() && !IsUnderwater()) StartDive();

        ImGui::Separator();
        ImGui::Text("Underwater Settings");
        ImGui::Text("Underwater: %s  blend=%.2f  water Y=%.1f", IsUnderwater() ? "yes" : "no",
                    transitionTimer, waterHeight);
        ImGui::DragFloat("Transition Speed", &transitionSpeed, 0.1f, 0.1f, 10.0f);
        ImGui::DragFloat("Dive Flash (EV)", &diveFlashEv, 0.05f, -4.0f, 4.0f);
        ImGui::DragFloat("Dive Flash (s)", &diveFlashDuration, 0.01f, 0.07f, 2.0f);
        ImGui::DragFloat("Emerge Flash (EV)", &emergeFlashEv, 0.05f, -4.0f, 4.0f);
        ImGui::DragFloat("Emerge Flash (s)", &emergeFlashDuration, 0.01f, 0.07f, 2.0f);
        if (ImGui::Button("Test Dive Flash")) {
            waterFlash_.Trigger(Chaso::GetRenderContext().GetPostProcess(), diveFlashEv, diveFlashDuration);
        }
        ImGui::SameLine();
        if (ImGui::Button("Test Emerge Flash")) {
            waterFlash_.Trigger(Chaso::GetRenderContext().GetPostProcess(), emergeFlashEv, emergeFlashDuration);
        }
        if (UnderwaterLook::DrawImGui(look)) {
            // 光の設定は水中に入る瞬間にしか流し込まないので、いじった値をその場で反映する
            if (auto* postProcess = Chaso::GetRenderContext().GetPostProcess()) {
                UnderwaterLook::SetupLight(postProcess, look, waterHeight, hasSunDir_ ? &sunDir_ : nullptr);
            }
        }

        ImGui::Separator();
        ImGui::Text("Ink Settings (タコの墨)");
        ink.DrawImGui();

        ImGui::Separator();
        ImGui::Text("Screen Droplets Settings (レンズ水滴・気泡演出)");
        ImGui::DragFloat("Droplet Duration", &dropletDuration, 0.1f, 0.5f, 10.0f);
        ImGui::SliderFloat("Max Intensity", &dropletMaxIntensity, 0.0f, 1.0f);
        ImGui::SliderFloat("Speed (正:下向き / 負:上向き)", &dropletSpeed, -5.0f, 5.0f);
        ImGui::SliderFloat("Distortion", &dropletDistortion, 0.0f, 0.2f);
        ImGui::SliderFloat("Scale", &dropletScale, 0.5f, 5.0f);
        if (ImGui::Button("Test Emerge Splash (水中→水上: 水膜が引いて水滴が流れ出る)")) {
            if (auto* postProcess = Chaso::GetRenderContext().GetPostProcess()) {
                StartScreenDroplets(postProcess, kDropletEmergeSpeed, Chaso::ScreenDropletSim::Mode::Surface);
            }
        }
        if (ImGui::Button("Test Dive Splash (水上→水中: 水面ラインが抜けて気泡が昇る)")) {
            if (auto* postProcess = Chaso::GetRenderContext().GetPostProcess()) {
                StartScreenDroplets(postProcess, kDropletDiveSpeed, Chaso::ScreenDropletSim::Mode::Dive);
            }
        }

        ImGui::Separator();
        TuningTable::Draw(TuningFields_(), "Action Tuning");
#endif
    }
};

// ============================================================================
// 水上 / 水中の状態（State パターン）
//   以前は isUnderwater の bool を毎フレーム位置と比べ、変わった瞬間に if / else で
//   着水・出水の演出を出していた。演出を「その状態に入った瞬間（OnEnter）」に置き、
//   水面を跨いだかの判定と次の状態の決定を各状態自身に持たせた。
//   OnCreate で最初の状態を入れるときは演出を出さない（playFx = false）。
// ============================================================================

/// @brief 水上にいる状態
class RailShooterController::SurfaceState final : public IState<RailShooterController> {
public:
    /// @brief 状態を作る
    /// @param playFx この状態に入ったときに出水の演出を出すか（OnCreate の初期状態では false）
    explicit SurfaceState(bool playFx) : playFx_(playFx) {}

    /// @brief 水中から上がってきたなら出水の演出を出す
    /// @param owner 自機
    /// @param machine ステートマシン（未使用）
    void OnEnter(RailShooterController& owner, StateMachine<RailShooterController>& machine) override {
        (void)machine;
        if (playFx_) owner.PlayEmergeFx();
    }

    /// @brief 水面より下に入ったら水中の状態へ移る
    /// @param owner 自機
    /// @param machine ステートマシン
    /// @param deltaTime 経過秒数（未使用）
    void OnUpdate(RailShooterController& owner, StateMachine<RailShooterController>& machine, float deltaTime) override;

    /// @brief 状態名
    /// @return "Surface"
    const char* Name() const override { return "Surface"; }

private:
    bool playFx_ = true; ///< 入ったときに出水の演出を出すか
};

/// @brief 水中にいる状態
class RailShooterController::UnderwaterState final : public IState<RailShooterController> {
public:
    /// @brief 状態を作る
    /// @param playFx この状態に入ったときに着水の演出を出すか（OnCreate の初期状態では false）
    explicit UnderwaterState(bool playFx) : playFx_(playFx) {}

    /// @brief 水上から飛び込んだなら着水の演出を出す
    /// @param owner 自機
    /// @param machine ステートマシン（未使用）
    void OnEnter(RailShooterController& owner, StateMachine<RailShooterController>& machine) override {
        (void)machine;
        if (playFx_) owner.PlayDiveFx();
    }

    /// @brief 水面より上に出たら水上の状態へ移る
    /// @param owner 自機
    /// @param machine ステートマシン
    /// @param deltaTime 経過秒数（未使用）
    void OnUpdate(RailShooterController& owner, StateMachine<RailShooterController>& machine, float deltaTime) override;

    /// @brief 状態名
    /// @return "Underwater"
    const char* Name() const override { return "Underwater"; }

private:
    bool playFx_ = true; ///< 入ったときに着水の演出を出すか
};

void RailShooterController::SurfaceState::OnUpdate(RailShooterController& owner,
                                                   StateMachine<RailShooterController>& machine, float deltaTime) {
    (void)deltaTime;
    if (owner.IsBelowWaterSurface()) {
        machine.ChangeState<UnderwaterState>(true);
    }
}

void RailShooterController::UnderwaterState::OnUpdate(RailShooterController& owner,
                                                      StateMachine<RailShooterController>& machine, float deltaTime) {
    (void)deltaTime;
    if (!owner.IsBelowWaterSurface()) {
        machine.ChangeState<SurfaceState>(true);
    }
}

// ============================================================================
// 生死の状態（State パターン）
//   以前は isDead / isGameCleared の 2 つの bool で、
//     - 被弾を受け付けるか、視点・射撃・墨を受け付けるか
//     - HUD の文字（スコア / STAGE CLEAR / GAME OVER）と全画面の帯（赤 / 緑 / 被弾フラッシュ）
//   を if / else の連鎖で分岐していた。これを「プレイ中 / クリア後 / 死亡」の 3 状態に分け、
//   各状態が自分の振る舞いを override する。
//     PlayingState --(レールの終点)--> ClearedState
//     PlayingState / ClearedState --(HP 0)--> DeadState（死亡からはどこへも行かない）
//   以前の実装でも「死亡」の表示が「クリア」より優先されていたので、死亡を終端にしても見た目は同じ。
// ============================================================================

/// @brief 生死の状態の基底。被弾の受け方と HUD の描き分けを持つ
class RailShooterController::LifeState : public IState<RailShooterController> {
public:
    /// @brief 視点操作・射撃・墨の受け付けなど、生きている前提の処理をしてよいか
    /// @return 生きていれば true
    virtual bool CanAct() const = 0;

    /// @brief ダメージを受ける
    /// @param owner 自機
    /// @param machine ステートマシン（死亡への遷移の予約に使う）
    /// @param damage 減らす HP 量
    virtual void TakeDamage(RailShooterController& owner, StateMachine<RailShooterController>& machine, int damage) = 0;

    /// @brief ポストプロセス後の HUD 文字を描く
    /// @param owner 自機
    /// @param layout HUD の配置
    virtual void DrawOverlayText(const RailShooterController& owner, const HudLayout& layout) const = 0;

    /// @brief 全画面の帯（赤 / 緑 / 被弾フラッシュ）を描く
    /// @param owner 自機
    /// @param screenW 画面の幅（ピクセル）
    /// @param screenH 画面の高さ（ピクセル）
    virtual void DrawScreenBand(const RailShooterController& owner, float screenW, float screenH) const = 0;
};

/// @brief 生きている状態の共通部分（プレイ中とクリア後で被弾の受け方は同じ）
class RailShooterController::AliveState : public RailShooterController::LifeState {
public:
    /// @brief 生きているので操作を受け付ける
    /// @return true
    bool CanAct() const override { return true; }

    /// @brief HP を減らし、無敵時間とカメラシェイクを開始する。HP が尽きたら死亡状態へ移る
    /// @param owner 自機
    /// @param machine ステートマシン
    /// @param damage 減らす HP 量
    /// @note 無敵時間中・見せ用デモ中は何もしない
    void TakeDamage(RailShooterController& owner, StateMachine<RailShooterController>& machine, int damage) override;
};

/// @brief プレイ中：左上にスコア、被弾直後は赤い全画面フラッシュ
class RailShooterController::PlayingState final : public RailShooterController::AliveState {
public:
    /// @brief レールの終点に着いたらクリア状態へ移る
    /// @param owner 自機
    /// @param machine ステートマシン
    /// @param deltaTime 経過秒数（未使用）
    void OnUpdate(RailShooterController& owner, StateMachine<RailShooterController>& machine, float deltaTime) override;

    /// @brief 左上にスコアを描く
    void DrawOverlayText(const RailShooterController& owner, const HudLayout& layout) const override {
        owner.DrawScoreText(layout);
    }

    /// @brief 被弾直後は無敵残り時間に比例した赤い全画面フラッシュ
    void DrawScreenBand(const RailShooterController& owner, float screenW, float screenH) const override {
        if (owner.invincibleTimer > 0.0f) {
            float flashAlpha = (owner.invincibleTimer / owner.invincibleDuration) * HudStyle::kDamageFlashAlpha;
            constexpr Chaso::Vector3 kRgb = HudStyle::kDamageFlashRgb;
            Chaso::DrawBox({ 0.0f, 0.0f }, { screenW, screenH },
                        { kRgb.x, kRgb.y, kRgb.z, flashAlpha });
        }
    }

    /// @brief 状態名
    /// @return "Playing"
    const char* Name() const override { return "Playing"; }
};

/// @brief クリア後（レールの終点に着いた）：緑の帯に STAGE CLEAR とスコア
class RailShooterController::ClearedState final : public RailShooterController::AliveState {
public:
    /// @brief クリア後は死亡以外へは移らない（死亡は被弾で AliveState::TakeDamage が決める）
    void OnUpdate(RailShooterController& owner, StateMachine<RailShooterController>& machine, float deltaTime) override {
        (void)owner;
        (void)machine;
        (void)deltaTime;
    }

    /// @brief 帯の上に STAGE CLEAR とスコアを描く
    void DrawOverlayText(const RailShooterController& owner, const HudLayout& layout) const override {
        owner.DrawClearText(layout);
    }

    /// @brief 画面の 40%〜60% に緑の帯
    void DrawScreenBand(const RailShooterController& owner, float screenW, float screenH) const override {
        (void)owner;
        Chaso::DrawBox({ 0.0f, screenH * HudStyle::kBandTop }, { screenW, screenH * HudStyle::kBandBottom },
                    HudStyle::kClearBandColor);
    }

    /// @brief 状態名
    /// @return "Cleared"
    const char* Name() const override { return "Cleared"; }
};

/// @brief 力尽きた：GAME OVER。被弾も操作も受け付けない
class RailShooterController::DeadState final : public RailShooterController::LifeState {
public:
    /// @brief 死亡した瞬間にシーン側へ "game_over" タグで通知する（DeathSinkScript などが見る）
    void OnEnter(RailShooterController& owner, StateMachine<RailShooterController>& machine) override {
        (void)machine;
        owner.NotifyGameOver();
    }

    /// @brief 死亡からはどこへも移らない
    void OnUpdate(RailShooterController& owner, StateMachine<RailShooterController>& machine, float deltaTime) override {
        (void)owner;
        (void)machine;
        (void)deltaTime;
    }

    /// @brief 操作は受け付けない
    /// @return false
    bool CanAct() const override { return false; }

    /// @brief 死亡済みなのでダメージは受けない
    void TakeDamage(RailShooterController& owner, StateMachine<RailShooterController>& machine, int damage) override {
        (void)owner;
        (void)machine;
        (void)damage;
    }

    /// @brief 画面中央に GAME OVER だけを出す
    void DrawOverlayText(const RailShooterController& owner, const HudLayout& layout) const override {
        owner.DrawGameOverText(layout);
    }

    /// @brief 画面の 40%〜60% に赤い帯
    void DrawScreenBand(const RailShooterController& owner, float screenW, float screenH) const override {
        (void)owner;
        Chaso::DrawBox({ 0.0f, screenH * HudStyle::kBandTop }, { screenW, screenH * HudStyle::kBandBottom },
                    HudStyle::kDeadBandColor);
    }

    /// @brief 状態名
    /// @return "Dead"
    const char* Name() const override { return "Dead"; }
};

void RailShooterController::AliveState::TakeDamage(RailShooterController& owner,
                                                   StateMachine<RailShooterController>& machine, int damage) {
    // 墨隠れ中は当たらない（出した直後なら直前回避になる）
    if (owner.cloakTimer_ > 0.0f) {
        owner.OnAttackWhileCloaked();
        return;
    }
    // 潜っている間は当たらない（潜航回避）
    if (owner.IsDiving()) {
        owner.OnAttackWhileDiving();
        return;
    }
    // 大墨を撃った直後は当たらない
    if (owner.bombInvincibleTimer_ > 0.0f) return;
    if (owner.invincibleTimer > 0.0f) return;
    // 見せ用デモ（ClearRunDemo）の間は被弾しない
    if (owner.GetEntity() && owner.GetEntity()->GetTagInt("demo_invincible", 0) == 1) return;
    // リザルトの「被ダメージ」。無敵中に弾いたぶんは上の早期 return で除外され、
    // HP を割り込んだぶん（オーバーキル）は数えない。
    GameSession::Get().AddDamageTaken((std::min)(damage, owner.hp));
    owner.hp -= damage;
    owner.invincibleTimer = owner.invincibleDuration;

    // 被弾の演出（射撃時の 2 倍の強さでカメラを揺らす）
    owner.currentCameraShake = owner.shakeMax * owner.p_.damageShakeScale;

    if (owner.hp <= 0) {
        owner.hp = 0;
        // 力尽きた瞬間は長めに止めて、とどめの一撃を見せる
        Chaso::Time::Get().HitStop(owner.deathHitStop, kHitStopScale);
        machine.ChangeState<DeadState>();
    } else {
        // 被弾の瞬間を一瞬止めて、当たったことをはっきり伝える
        Chaso::Time::Get().HitStop(owner.damageHitStop, kHitStopScale);
    }
}

void RailShooterController::PlayingState::OnUpdate(RailShooterController& owner,
                                                   StateMachine<RailShooterController>& machine, float deltaTime) {
    (void)deltaTime;
    if (owner.railFinished_) {
        machine.ChangeState<ClearedState>();
    }
}

// ============================================================================
// 状態クラスを使う RailShooterController のメンバ関数
// ============================================================================

bool RailShooterController::IsUnderwater() const {
    return waterFsm_.IsIn<UnderwaterState>();
}

bool RailShooterController::IsDead() const {
    const LifeState* life = lifeFsm_.As<LifeState>();
    return life && !life->CanAct();
}

void RailShooterController::InitWaterState(bool startUnderwater) {
    if (startUnderwater) {
        waterFsm_.ChangeState<UnderwaterState>(false);
    } else {
        waterFsm_.ChangeState<SurfaceState>(false);
    }
    waterFsm_.ApplyPending(*this);
}

void RailShooterController::EnsureLifeState() {
    if (lifeFsm_.HasState()) return;
    lifeFsm_.ChangeState<PlayingState>();
    lifeFsm_.ApplyPending(*this);
}

void RailShooterController::DrawLifeOverlayText(const HudLayout& layout) {
    EnsureLifeState();
    if (const LifeState* life = lifeFsm_.As<LifeState>()) {
        life->DrawOverlayText(*this, layout);
    }
}

void RailShooterController::DrawLifeScreenBand(float screenW, float screenH) {
    EnsureLifeState();
    if (const LifeState* life = lifeFsm_.As<LifeState>()) {
        life->DrawScreenBand(*this, screenW, screenH);
    }
}

void RailShooterController::TakeDamage(int damage) {
    EnsureLifeState();
    if (LifeState* life = lifeFsm_.As<LifeState>()) {
        life->TakeDamage(*this, lifeFsm_, damage);
    }
    // 死亡はこの場で確定させる（同じフレームの墨・視点・射撃の判定に間に合わせるため。以前と同じタイミング）
    lifeFsm_.ApplyPending(*this);
}

REGISTER_SCRIPT(RailShooterController)
