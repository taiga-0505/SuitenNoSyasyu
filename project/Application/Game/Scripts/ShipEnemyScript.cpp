#include "EnemyBaseScript.h"
#include "ECS/ScriptRegistry.h"
#include "ECS/TransformComponent.h"
#include "ECS/CameraComponent.h"
#include "ECS/ColliderComponent.h"
#include "ECS/PrimitiveMeshComponent.h"
#include "ECS/NativeScriptComponent.h"
#include "Common/Math/MathUtils.h"
#include "Common/Log/Log.h"
#include "Scene.h"
#include "RenderCommon.h"
#include "Game/Framework/EntityPool.h"
#include "Game/Framework/PlayerActions.h"
#include "Game/Framework/StateMachine.h"
#include "Game/Framework/TuningTable.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <random>

#include "Game/Framework/TagCodec.h"
#if RC_ENABLE_IMGUI
#include "imgui/imgui.h"
#endif

// =====================================================================
// T-15: 新規敵タイプ「船」
// =====================================================================
// サメ（SharkEnemyScript）が「まっすぐ突っ込んでくる近接」なのに対し、
// 船は「旋回が遅く、横腹を向けて撃つ砲撃艦」にした。
// 敵の種類が増えても戦い方が変わらないと意味がないため、
// 移動と攻撃の両方でサメと別の性質を持たせている。
//
// 船らしさの本体は次の 2 つの制約:
//   ・船首方向にしか進めない（真横へは動けない）
//   ・旋回が遅い（既定 35°/s）
// この制約があるだけで「回り込まれる前に叩く」という判断が生まれる。
//
// 上下動と傾きは持たない
// ----------------------
// Y と pitch / roll は BuoyancyScript（C-01 / C-02）に任せる。
// 同じエンティティに BuoyancyScript を一緒に付けて使う前提で、
// このスクリプトが書くのは XZ 座標と船首方位（rotation.y）だけ。
// 担当が重ならないので、2 つのスクリプトが同じ値を取り合うことがない。
//
// 撃沈されたときも自前で沈めず、`flooding` タグを立てて
// BuoyancyScript に実効密度比を上げてもらう（＝船体が浸水して沈む）。
// 位置を直接下げるより、波に揺られながら沈んでいくぶん自然になる。
//
// 想定する運用
// ------------
// A-03 のウェーブ戦闘で使う敵。ウェーブ中はレールが止まるのでプレイヤーは
// その場に留まる。
// 逆に**レール移動中のプレイヤーには追随できない**（速力 4.5 に対して
// レールは 5.0）。これは意図した挙動で、振り切られた砲艦は脅威でなくなる。
//
// 持ち場は自機の正面の扇形
// ------------------------
// 自機の視点は正面から ±80° までしか振れない（RailShooterController の maxYawDeg）。
// 以前は自機の周りを一周していたため、周回のたびに背後へ回り込み、
// その間は撃ち返せない・船も撃ってこない「何も起きない時間」ができていた。
// いまは自機を中心に preferredDistance の円を回りつつ、正面から ±frontArcDeg を
// 超えたら回る向きを反転する（＝正面の扇の中を往復する）。反転は外側へ大回りで切り返す。
// 何かの拍子に扇の外（+20°）へ出たら、旋回と速力を上げて正面へ戻る（recover）。
// 数値検証（静止した自機・既定値）では、定常時の最大方位 62〜68°（視点限界 80° 以内）、
// 斉射可能な時間は 7〜8 割、背後から出現した場合も 2〜5 秒で視界へ戻る。
//
// 行動段階（State Pattern）
// ------------------------
// 巡航 Patrol → 交戦 Engage → 斉射 Firing → 再装填 Reload → 交戦 Engage → ...
// 以前は enum ShipState + switch で、斉射の残弾・再装填タイマーが本体のメンバに並んでいた。
// 状態ごとにクラスへ分け、各状態が「その状態で何をするか」と「次にどの状態へ行くか」を持つ。
// 操船（円を回る・扇の中で切り返す）はどの状態でも続けるので本体側に残し、
// 「交戦中か（Patrol 以外か）」だけを状態から読む。

/// @brief 旋回の遅い砲撃艦
class ShipEnemyScript : public EnemyBaseScript {
public:
    /// @brief 船首方向・左右の砲の位置・交戦距離をギズモ描画する（debugDraw が偽なら何もしない）
    void OnDebugRender() override {
        if (!debugDraw_) return;
        auto* tr = GetComponent<Chaso::TransformComponent>();
        if (!tr) return;

        const Chaso::Vector4 col = kDebugColor;
        const float fx = std::sin(headingY_);
        const float fz = std::cos(headingY_);

        // 船首方向（進める向きはこれ 1 本だけ、というのが船の制約）
        Chaso::DrawLine3D(tr->position,
                       { tr->position.x + fx * kDebugHeadingLength, tr->position.y,
                         tr->position.z + fz * kDebugHeadingLength },
                       col, true);
        // 左右の砲の位置
        const float rx = fz, rz = -fx;
        for (float s : { 1.0f, -1.0f }) {
            Chaso::DrawWireSphere3D({ tr->position.x + rx * p_.gunOffset * s,
                                   tr->position.y + p_.gunHeight,
                                   tr->position.z + rz * p_.gunOffset * s },
                                 kDebugGunSphereRadius, col, kDebugGunSphereSlices, kDebugGunSphereStacks, true);
        }
        // 保とうとしている交戦距離
        Chaso::DrawWireSphere3D(tr->position, p_.preferredDistance,
                             { col.x, col.y, col.z, kDebugRangeAlpha }, kDebugRangeSlices, kDebugRangeStacks, true);

        // 持ち場（自機の正面の扇）の両端。recover 中は赤
        if (hasLastTarget_ && hasFrontYaw_) {
            const Chaso::Vector4 arcCol = recovering_ ? kDebugArcRecoverColor : kDebugArcColor;
            const float len = EngageRadius() * kDebugArcLengthMul;
            const float arc = std::clamp(p_.frontArcDeg, kFrontArcMinDeg, kFrontArcMaxDeg) * kDeg2Rad;
            for (float s : { 1.0f, -1.0f }) {
                const float a = frontYaw_ + arc * s;
                Chaso::DrawLine3D({ lastTargetPos_.x, tr->position.y, lastTargetPos_.z },
                               { lastTargetPos_.x + std::sin(a) * len, tr->position.y,
                                 lastTargetPos_.z + std::cos(a) * len },
                               arcCol, true);
            }
        }
    }

#if RC_ENABLE_IMGUI
    /// @brief インスペクタに状態表示・各パラメータの編集欄・斉射サイクルの目安を表示する
    /// @details 状態クラスの完全型が必要なため、本体はクラス定義の外に書く。
    void OnImGui() override;
#endif

protected:
    /// @brief 基底の体力に加えて、船のパラメータを JSON へ書き出す
    /// @details float の調整値は TuningFields_() の表から書き出す（キー名は以前と同じ）。
    /// @return 全パラメータを格納した json
    nlohmann::json Serialize() override {
        nlohmann::json j = EnemyBaseScript::Serialize(); // hp / maxHp / deathDuration
        TuningTable::Save(j, TuningFields_());
        j["requireInView"] = requireInView_;
        j["volleyCount"] = volleyCount_;
        j["bulletType"] = bulletType_;
        j["debugDraw"] = debugDraw_;
        return j;
    }

    /// @brief JSON から基底の体力と船のパラメータを読み込む（含まれる項目だけ上書きする）
    /// @param j 読み込み元の json
    void Deserialize(const nlohmann::json& j) override {
        EnemyBaseScript::Deserialize(j);
        TuningTable::Load(j, TuningFields_());
        if (j.contains("requireInView")) requireInView_ = j["requireInView"].get<bool>();
        if (j.contains("volleyCount")) volleyCount_ = j["volleyCount"].get<int>();
        if (j.contains("bulletType")) bulletType_ = j["bulletType"].get<int>();
        if (j.contains("debugDraw")) debugDraw_ = j["debugDraw"].get<bool>();
    }

    /// @brief 船としての既定値（HP・撃破演出時間）を設定し、出現位置・船首方位・巡航の回り方を決める
    /// @details 状態クラスの完全型が必要なため、本体はクラス定義の外に書く。
    void OnCreate() override;

    /// @brief 目標の速度推定、状態の更新（巡航・交戦・斉射・再装填）、操船を行う
    /// @param deltaTime 前フレームからの経過秒数
    /// @note 書き込むのは XZ 座標と rotation.y のみ。Y と pitch / roll は BuoyancyScript の担当。
    ///       撃沈後は呼ばれない（基底の Template Method が OnUpdateDefeated 側へ振り分ける）。
    ///       沈める処理は BuoyancyScript に任せる（OnEnemyDefeated で flooding タグを立てる）。
    void OnUpdateAlive(float deltaTime) override;

    /// @brief 撃沈された瞬間に、船体を浸水させる
    /// @details 位置を直接下げるのではなく、BuoyancyScript に実効密度比を
    ///          上げてもらう。波に揺られながら沈むので自然に見えるうえ、
    ///          浮力側と位置を取り合うこともない。
    void OnEnemyDefeated() override {
        if (Chaso::Entity* self = GetEntity()) {
            self->SetTag("flooding", 1);
        }
        Chaso::Log::Print("[ShipEnemyScript] sinking");
    }

    /// @brief 大物なので、撃沈の瞬間は長めに止めてから少しスローで沈み始めを見せる
    /// @return 既定では 0.12 秒ほぼ停止 + 0.35 倍速を 0.8 秒（最後の 0.4 秒で等速へ）
    TimeFx DefeatTimeFx() const override {
        TimeFx fx;
        fx.hitStop = p_.defeatHitStop;
        fx.slowScale = p_.defeatSlowScale;
        fx.slowDuration = p_.defeatSlowDuration;
        fx.slowRecover = p_.defeatSlowRecover;
        return fx;
    }

    /// @brief HP が多い（既定 40）ので、被弾ごとにごく短く「ほぼ止める」で当たりの手応えを出す
    /// @return 既定では 0.02 秒、0.1 倍速
    TimeFx DamageTimeFx() const override {
        TimeFx fx;
        fx.hitStop = p_.damageHitStop;
        fx.hitStopScale = p_.damageHitStopScale;
        return fx;
    }

private:
    // --- 状態クラス（private な入れ子クラスなので friend 無しで本体の private メンバを使える） ---
    class PatrolState; ///< プレイヤーを見つけるまで、出現地点のまわりを巡航する
    class EngageState; ///< 横腹を向ける位置へ回り込む
    class FiringState; ///< 斉射中（操船は続ける）
    class ReloadState; ///< 再装填中

    /// @brief 1 フレーム分の「目標との位置関係」。本体が計算し、状態クラスが読む
    /// @details 不変条件の無い受け渡し用のデータなので struct のままにしている。
    struct Sense {
        Chaso::Scene* scene = nullptr;                       ///< 砲弾を出すシーン
        Chaso::TransformComponent* tr = nullptr;             ///< 自身の Transform
        const Chaso::TransformComponent* targetTr = nullptr; ///< 目標（自機）の Transform
        float dx = 0.0f;                              ///< 船から目標への X 方向の差
        float dz = 0.0f;                              ///< 船から目標への Z 方向の差
        float dist = 0.0f;                            ///< 船と目標の XZ 平面上の距離
        float orbitRadius = 0.0f;                     ///< 交戦時に回る円の半径
    };

    static constexpr float kPi = 3.14159265358979f;
    static constexpr float kDeg2Rad = kPi / 180.0f;
    /// @brief 交戦をやめる距離の倍率（探知距離ちょうどで切ると境目でばたつく）
    static constexpr float kDisengageMargin = 1.35f;
    /// @brief 持ち場の扇からこの角度(度)以上はみ出したら recover に入る（戻りは扇の内側に入ったとき）
    static constexpr float kRecoverEnterMarginDeg = 20.0f;
    /// @brief 回る向きを反転したあと、次の反転を受け付けるまでの秒数（切り返し中のばたつき防止）
    static constexpr float kFlipCooldown = 3.0f;
    /// @brief 「円の上にいる」とみなす幅（半径に対する比）。この中なら切り返しを外回りに固定する
    static constexpr float kForcedTurnBand = 0.35f;
    /// @brief 外回りの固定を解く角度差(度)。目標の向きとの差がこれ未満になったら通常の操舵へ戻す
    static constexpr float kForcedTurnReleaseDeg = 60.0f;
    /// @brief 交戦半径の下限＝旋回半径のこの倍数。小さい円では切り返しが間に合わず円から外れる
    static constexpr float kMinOrbitTurnRadii = 3.0f;
    /// @brief 自機が止まっているとみなす速さ(m/s)。これ未満のときだけ recover で増速する
    static constexpr float kTargetStillSpeed = 1.0f;

    /// @brief 船の既定の HP（データ側で指定があればそちらを優先する）
    static constexpr int kDefaultHp = 40;
    /// @brief 撃沈演出の既定の長さ(秒)。浸水して沈みきるのを見せるぶん長め（データ側の指定を優先）
    static constexpr float kDefaultDeathDuration = 6.0f;

    static constexpr float kFrontArcMinDeg = 5.0f;           ///< 持ち場の扇の半角の下限(度)
    static constexpr float kFrontArcMaxDeg = 170.0f;         ///< 持ち場の扇の半角の上限(度)
    static constexpr float kMinTurnRateDeg = 1.0f;           ///< 旋回半径を求めるときの旋回速度の下限(度/秒)。0 除算よけ
    static constexpr float kMaxBroadsideToleranceDeg = 89.0f; ///< 横腹とみなす許容角の上限(度)。90 だと常に撃ててしまう
    static constexpr float kRightAngleDeg = 90.0f;           ///< 直角(度)。船首から見た真横の角度
    static constexpr float kMinShellSpeed = 1.0f;            ///< 弾道計算に使う砲弾速度の下限(m/s)。0 除算よけ

    static constexpr float kMinDeltaTime = 1e-5f;    ///< これ以下の経過時間では速度を推定しない（0 除算よけ）
    static constexpr float kMinViewDistance = 0.01f; ///< これより近いと視界判定を省いて「見えている」扱いにする
    static constexpr float kMinLength = 1e-3f;       ///< 距離・半径・方向の長さがこれ未満なら正規化しない
    static constexpr float kMinBlendLength = 1e-4f;  ///< 半径方向と接線方向の合成がこれ未満なら半径方向を使う
    static constexpr float kInitialBestTurn = 1e9f;  ///< 旋回量の最小値探しの初期値（どの旋回量よりも大きい値）
    static constexpr float kShootRadiusTagScale = 100.0f; ///< shoot_radius タグへ渡すときの倍率（半径を 100 倍の整数にする）
    static constexpr int kMaxVolleyCount = 12;            ///< Inspector で設定できる 1 斉射の弾数の上限

    // --- デバッグ描画 ---
    static constexpr Chaso::Vector4 kDebugColor = { 1.0f, 0.75f, 0.2f, 1.0f };           ///< 船首・砲・交戦円の色
    static constexpr Chaso::Vector4 kDebugArcColor = { 0.3f, 0.9f, 1.0f, 0.6f };         ///< 持ち場の扇の端の色
    static constexpr Chaso::Vector4 kDebugArcRecoverColor = { 1.0f, 0.2f, 0.2f, 0.8f };  ///< recover 中の扇の端の色
    static constexpr float kDebugHeadingLength = 6.0f;   ///< 船首方向の線の長さ(m)
    static constexpr float kDebugGunSphereRadius = 0.35f; ///< 砲の位置を示す球の半径(m)
    static constexpr int   kDebugGunSphereSlices = 8;     ///< 砲の位置を示す球の経度方向の分割数
    static constexpr int   kDebugGunSphereStacks = 8;     ///< 砲の位置を示す球の緯度方向の分割数
    static constexpr float kDebugRangeAlpha = 0.35f;      ///< 交戦円の不透明度
    static constexpr int   kDebugRangeSlices = 24;        ///< 交戦円の球の経度方向の分割数
    static constexpr int   kDebugRangeStacks = 3;         ///< 交戦円の球の緯度方向の分割数
    static constexpr float kDebugArcLengthMul = 1.5f;     ///< 扇の端の線の長さ（交戦半径に対する倍率）

    /// @brief 0..1 の一様乱数を返す
    /// @return 0 以上 1 未満の乱数
    static float RandomUnit() {
        static std::mt19937 engine{ std::random_device{}() };
        static std::uniform_real_distribution<float> dist(0.0f, 1.0f);
        return dist(engine);
    }

    /// @brief 角度を -π..π に丸める
    /// @param a 角度 (rad)
    /// @return -π..π に丸めた角度 (rad)
    static float WrapPi(float a) {
        const float twoPi = kPi * 2.0f;
        while (a > kPi)  a -= twoPi;
        while (a < -kPi) a += twoPi;
        return a;
    }

    /// @brief プレイヤー（カメラ）を探す。見つけたものはキャッシュする
    /// @param scene 検索するシーン
    /// @return カメラを持つエンティティ。無ければ nullptr
    Chaso::Entity* FindTarget(Chaso::Scene* scene) {
        if (auto cached = cachedTarget_.lock()) {
            if (!cached->IsPendingDestroy() && cached->IsActive()) return cached.get();
        }
        for (auto& e : scene->GetEntities()) {
            if (e && e->HasComponent<Chaso::CameraComponent>()) {
                cachedTarget_ = e;
                return e.get();
            }
        }
        return nullptr;
    }

    /// @brief 目標の速度を差分から推定する（偏差射撃に使う）
    /// @details レール上のプレイヤーはほぼ等速なので線形予測でよく当たる。
    ///          生の差分はフレーム単位で暴れるので指数平滑を掛けている。
    /// @param pos 目標の現在位置
    /// @param deltaTime 前フレームからの経過秒数
    void UpdateTargetVelocity(const Chaso::Vector3& pos, float deltaTime) {
        if (hasLastTarget_ && deltaTime > kMinDeltaTime) {
            const Chaso::Vector3 raw = { (pos.x - lastTargetPos_.x) / deltaTime,
                                      (pos.y - lastTargetPos_.y) / deltaTime,
                                      (pos.z - lastTargetPos_.z) / deltaTime };
            const float t = Chaso::ExpSmoothingFactor(p_.targetVelSmoothing, deltaTime);
            targetVel_ = Chaso::Lerp(targetVel_, raw, t);
        }
        lastTargetPos_ = pos;
        hasLastTarget_ = true;
    }

    /// @brief プレイヤーの視界に入っているか（見えない位置から撃たれないようにする）
    /// @param targetTr 目標（プレイヤー）の Transform
    /// @param dx 船から目標への X 方向の差
    /// @param dz 船から目標への Z 方向の差
    /// @param dist 船と目標の XZ 平面上の距離
    /// @return 視界内なら true（requireInView が偽なら常に true）
    bool IsSeenBy(const Chaso::TransformComponent* targetTr, float dx, float dz, float dist) const {
        if (!requireInView_) return true;
        if (dist < kMinViewDistance) return true;
        const float cy = std::cos(targetTr->rotation.y);
        const float sy = std::sin(targetTr->rotation.y);
        // 目標から見た自分の方向（-dx, -dz）と目標の前方との内積
        const float dot = sy * (-dx / dist) + cy * (-dz / dist);
        return dot > p_.viewDot;
    }

    /// @brief 「自機の正面」の向きを更新する
    /// @details RailShooterController が出す視点の基準の向き（base_yaw_mrad タグ）を優先する。
    ///          タグが無いとき（別の操作スクリプト等）は、最初に見たカメラの向きで固定する。
    ///          毎フレームのカメラの向きを使うと、視点を振るたびに持ち場が動いてしまう。
    /// @param target 自機のエンティティ
    /// @param targetTr 自機の Transform
    void UpdateFrontYaw(const Chaso::Entity* target, const Chaso::TransformComponent* targetTr) {
        if (target && target->HasTag("base_yaw_mrad")) {
            frontYaw_ = TagCodec::FromMilli(target->GetTagInt("base_yaw_mrad", 0));
            hasFrontYaw_ = true;
        } else if (!hasFrontYaw_) {
            frontYaw_ = targetTr->rotation.y;
            hasFrontYaw_ = true;
        }
    }

    /// @brief 交戦時に自機の周りを回る半径（preferredDistance。ただし旋回半径の kMinOrbitTurnRadii 倍が下限）
    /// @return 半径(m)
    float EngageRadius() const {
        const float omega = (std::max)(p_.turnRateDeg, kMinTurnRateDeg) * kDeg2Rad;
        const float turnRadius = (std::max)(p_.engageSpeed, 0.0f) / omega;
        return (std::max)(p_.preferredDistance, turnRadius * kMinOrbitTurnRadii);
    }

    /// @brief 回り込む向きを「旋回量が少ないほう」で決める
    /// @param from 船の現在位置
    /// @param center 回り込む中心
    /// @param radius 回る半径
    /// @return 回り込む向き（+1 / -1）
    float ChooseCircleSign(const Chaso::Vector3& from, const Chaso::Vector3& center, float radius) const {
        float best = 1.0f;
        float bestTurn = kInitialBestTurn;
        for (float sign : { 1.0f, -1.0f }) {
            const Chaso::Vector3 d = OrbitDirection(from, center, radius, sign);
            const float need = std::fabs(WrapPi(std::atan2(d.x, d.z) - headingY_));
            if (need < bestTurn) { bestTurn = need; best = sign; }
        }
        return best;
    }

    /// @brief 目標点のまわりを半径 radius で回るために進みたい方向（XZ・単位長）
    /// @details 半径方向と接線方向のブレンド。
    ///          遠ければ内向き、近ければ外向き、ちょうどなら接線になる。
    ///          接線成分に sqrt(1 - e^2) を掛けてあるので合成は常に単位長。
    ///          「接線を向く」＝「目標に横腹を向ける」なので、
    ///          距離を保つ操船と砲門を向ける操船が 1 本の式で両立する。
    /// @param from 船の現在位置
    /// @param center 回る中心
    /// @param radius 回る半径
    /// @param sign 回る向き（+1 / -1）
    /// @return 進みたい方向（XZ 平面上の単位ベクトル）
    Chaso::Vector3 OrbitDirection(const Chaso::Vector3& from, const Chaso::Vector3& center,
                               float radius, float sign) const {
        float tx = center.x - from.x;
        float tz = center.z - from.z;
        const float dist = std::sqrt(tx * tx + tz * tz);
        if (dist < kMinLength) return { 0.0f, 0.0f, 1.0f };
        tx /= dist;
        tz /= dist;

        // e: 半径からのずれの比（-1..1）。正なら外側にいるので内向き成分、負なら外向き成分になる
        const float r = (std::max)(radius, kMinLength);
        const float e = std::clamp((dist - r) / r, -1.0f, 1.0f);
        const float tanW = std::sqrt((std::max)(0.0f, 1.0f - e * e));

        const float dx = tx * e + (-tz * sign) * tanW;
        const float dz = tz * e + (tx * sign) * tanW;
        const float len = std::sqrt(dx * dx + dz * dz);
        if (len < kMinBlendLength) return { tx, 0.0f, tz };
        return { dx / len, 0.0f, dz / len };
    }

    /// @brief 船首を desired へ向ける（旋回速度の上限つき）
    /// @details forcedTurn_ が立っている間は、目標との角度差が大きくても決めた側へ回す
    ///          （切り返しで逆を向くとき、近道が自機側になると内回りして突っ込むため）。
    /// @param desired 向けたい方向（XZ）
    /// @param deltaTime 前フレームからの経過秒数
    /// @param turnMul 旋回速度の倍率（recover 中に上げる）
    void SteerTowards(const Chaso::Vector3& desired, float deltaTime, float turnMul) {
        const float target = std::atan2(desired.x, desired.z);
        const float maxStep = (std::max)(p_.turnRateDeg, 0.0f) * turnMul * kDeg2Rad * deltaTime;
        float d = WrapPi(target - headingY_);
        if (forcedTurn_ != 0) {
            if (std::fabs(d) < kForcedTurnReleaseDeg * kDeg2Rad) {
                forcedTurn_ = 0;
            } else if (forcedTurn_ > 0 && d < 0.0f) {
                d += kPi * 2.0f;
            } else if (forcedTurn_ < 0 && d > 0.0f) {
                d -= kPi * 2.0f;
            }
        }
        headingY_ = (std::fabs(d) <= maxStep)
                        ? WrapPi(target)
                        : WrapPi(headingY_ + (d > 0.0f ? maxStep : -maxStep));
    }

    /// @brief 撃てる状態か（距離が射程内で、かつ横腹を向けている）
    /// @param dx 船から目標への X 方向の差
    /// @param dz 船から目標への Z 方向の差
    /// @param dist 船と目標の XZ 平面上の距離
    /// @return 撃てるなら true
    bool CanFire(float dx, float dz, float dist) const {
        if (dist < p_.fireMinDistance || dist > p_.fireMaxDistance) return false;
        if (dist < kMinLength) return false;

        const float fx = std::sin(headingY_);
        const float fz = std::cos(headingY_);
        // 船首と目標方向の内積。0 に近いほど真横。
        const float align = fx * (dx / dist) + fz * (dz / dist);
        // 許容 35 度なら、船首から見て 55〜125 度の範囲を「横腹」とみなす
        const float limit = std::cos(
            (kRightAngleDeg - std::clamp(p_.broadsideToleranceDeg, 0.0f, kMaxBroadsideToleranceDeg)) * kDeg2Rad);
        return std::fabs(align) <= limit;
    }

    /// @brief 砲弾を 1 発撃つ
    /// @param scene 砲弾を生成するシーン
    /// @param tr 船の Transform
    /// @param targetPos 目標（プレイヤー）の位置
    /// @note 目標側の舷の砲から、偏差と落下を補正した狙点へ向けて撃つ。
    void FireShell(Chaso::Scene* scene, const Chaso::TransformComponent* tr, const Chaso::Vector3& targetPos) {
        const float fx = std::sin(headingY_);
        const float fz = std::cos(headingY_);
        const float rx = fz;   // 右舷方向
        const float rz = -fx;

        // 目標がどちら舷にいるかで、使う砲を決める
        const float side =
            (rx * (targetPos.x - tr->position.x) + rz * (targetPos.z - tr->position.z)) >= 0.0f
                ? 1.0f : -1.0f;

        const Chaso::Vector3 muzzle = { tr->position.x + rx * p_.gunOffset * side,
                                     tr->position.y + p_.gunHeight,
                                     tr->position.z + rz * p_.gunOffset * side };

        // 砲口から狙点への単位方向を求める
        const Chaso::Vector3 aim = SolveAimPoint(muzzle, targetPos);

        float dirX = aim.x - muzzle.x;
        float dirY = aim.y - muzzle.y;
        float dirZ = aim.z - muzzle.z;
        const float len = std::sqrt(dirX * dirX + dirY * dirY + dirZ * dirZ);
        if (len < kMinLength) return;
        dirX /= len; dirY /= len; dirZ /= len;

        // 散り。Y 軸まわりに少し回すだけで十分ばらける
        if (p_.spreadDeg > 0.0f) {
            const float a = (RandomUnit() * 2.0f - 1.0f) * p_.spreadDeg * kDeg2Rad;
            const float c = std::cos(a), s = std::sin(a);
            const float nx = dirX * c + dirZ * s;
            const float nz = -dirX * s + dirZ * c;
            dirX = nx; dirZ = nz;
        }

        SpawnShell(scene, muzzle, { dirX, dirY, dirZ });
    }

    /// @brief 砲弾の狙点を解く（未来位置の予測＋落下ぶんの持ち上げ）
    /// @details WaterBullet は毎フレーム velocity.y に重力を足すため、
    ///          目標を直接狙うと必ず下へ外れる。28m 先で 2.4m、40m 先では 4.9m 落ちる。
    ///          落下量は飛翔時間から決まり、飛翔時間は狙点までの距離から決まるので、
    ///          2 回ほど反復して両者を折り合わせる。
    ///          数値検証では、静止目標で誤差 0.05m、横切る目標でも 0.32m まで詰まる
    ///          （補正なしだとそれぞれ 2.41m / 5.61m）。
    /// @param muzzle 砲口の位置
    /// @param targetPos 目標の現在位置
    /// @return 狙うべき点
    Chaso::Vector3 SolveAimPoint(const Chaso::Vector3& muzzle, const Chaso::Vector3& targetPos) const {
        const float speed = (std::max)(p_.shellSpeed, kMinShellSpeed);
        const float shellGravity = ShellGravityFor(bulletType_);
        Chaso::Vector3 aim = targetPos;

        for (int i = 0; i < kAimIterations; ++i) {
            const float dx = aim.x - muzzle.x;
            const float dy = aim.y - muzzle.y;
            const float dz = aim.z - muzzle.z;
            const float flight = std::sqrt(dx * dx + dy * dy + dz * dz) / speed;

            aim.x = targetPos.x + targetVel_.x * flight * p_.leadFactor;
            aim.y = targetPos.y + targetVel_.y * flight * p_.leadFactor
                  + 0.5f * shellGravity * flight * flight;
            aim.z = targetPos.z + targetVel_.z * flight * p_.leadFactor;
        }
        return aim;
    }

    /// @brief 砲弾エンティティを出す（EnemyBullet の Object Pool から取り出す）
    /// @param scene 砲弾を生成するシーン
    /// @param pos 発射位置（砲口）
    /// @param dir 発射方向（単位ベクトル）
    void SpawnShell(Chaso::Scene* scene, const Chaso::Vector3& pos, const Chaso::Vector3& dir) {
        // 非アクティブな EnemyBullet があれば再利用し、無ければ新規に作る（規則は EntityPool に集約）
        EntityPool::Lease lease = shellPool_.Acquire(*scene);
        std::shared_ptr<Chaso::Entity> shell = lease.entity;
        const bool isNew = lease.isNew;
        if (!shell) return;

        auto* btr = shell->GetComponent<Chaso::TransformComponent>();
        if (!btr) btr = &shell->AddComponent<Chaso::TransformComponent>();
        btr->position = pos;
        btr->scale = { p_.shellScale, p_.shellScale, p_.shellScale };

        auto* pm = shell->GetComponent<Chaso::PrimitiveMeshComponent>();
        if (!pm) {
            pm = &shell->AddComponent<Chaso::PrimitiveMeshComponent>();
            pm->type = Chaso::PrimitiveType::Sphere;
        }
        // 水の質感で描く（以前は DataDrivenScene がエンティティ名で判定していた）
        pm->drawStyle = Chaso::PrimitiveDrawStyle::Water;
        // EnemyBullet のプールは EnemyAI と共有していて、あちらは弾を赤く塗る。
        // 使い回した弾がそのままだと砲弾が赤く出るので、毎回塗り直す。
        pm->color = kShellColor;
        if (pm->meshHandle >= 0) {
            if (auto* mat = Chaso::GetPrimitiveMeshMaterialPtr(pm->meshHandle)) {
                mat->color = kShellColor;
            }
        }

        // 当たり判定（トリガー）と弾の挙動スクリプトを付ける。再利用時は既存のものを使う
        auto* col = shell->GetComponent<Chaso::ColliderComponent>();
        if (!col) col = &shell->AddComponent<Chaso::ColliderComponent>();
        col->shape = Chaso::ColliderComponent::Shape::Sphere;
        col->radius = p_.shellRadius;
        col->isTrigger = true;

        auto* nsc = shell->GetComponent<Chaso::NativeScriptComponent>();
        if (!nsc) {
            nsc = &shell->AddComponent<Chaso::NativeScriptComponent>();
            nsc->AddScript("WaterBullet");
            nsc->SetScene(scene);
            if (GetSceneContext()) nsc->SetSceneContext(GetSceneContext());
        }

        // WaterBullet は向きと速さをタグで受け取る（既存の作法に合わせる）。
        // 方向は 1000 倍、速さは 10 倍した整数で渡す。
        shell->SetTag("dir_x", TagCodec::ToMilli(dir.x));
        shell->SetTag("dir_y", TagCodec::ToMilli(dir.y));
        shell->SetTag("dir_z", TagCodec::ToMilli(dir.z));
        shell->SetTag("bullet_speed", TagCodec::ToDeci(p_.shellSpeed));
        shell->SetTag("bullet_type", SanitizeBulletType(bulletType_));
        // 砲弾は自機の弾で撃ち落とせる（判定は WaterBullet 側）。半径は 100 倍の整数
        shell->SetTag("shootable", 1);
        // 弾き返しの返し先（撃ち落とされたら自機がこの船へ墨弾を返す）
        if (Chaso::Entity* me = GetEntity()) PlayerActions::SetOwner(*shell, me->Guid());
        shell->SetTag("shoot_radius", static_cast<int>(p_.shellShootRadius * kShootRadiusTagScale));

        if (isNew) {
            scene->InitDynamicEntityRuntime(*shell);
            // 生成直後に PrimitiveMesh の Transform を合わせて原点でのチラつきを防ぐ。
            // ハンドルは Init が入れたものを読み直す。
            if (auto* newPm = shell->GetComponent<Chaso::PrimitiveMeshComponent>()) {
                if (newPm->meshHandle >= 0) {
                    if (auto* pmTr = Chaso::GetPrimitiveMeshTransformPtr(newPm->meshHandle)) {
                        pmTr->scale = btr->scale;
                        pmTr->rotation = btr->rotation;
                        pmTr->translation = btr->position;
                    }
                }
            }
        }
    }

    /// @brief 弾種を実際に撃てるものへ丸める（1＝拡散は EnemyBullet では機能しない）
    /// @param t 指定された弾種
    /// @return 2 なら 2、それ以外は 0
    static int SanitizeBulletType(int t) { return (t == kBulletTypeHeavy) ? kBulletTypeHeavy : kBulletTypeNormal; }

    /// @brief 弾種ごとに掛かっている重力の大きさ(m/s^2)
    /// @warning WaterBullet.cpp の `gravity` の初期値と分岐に揃えること
    ///          （通常 -3.0 / 重量弾 -6.0）。片方だけ変えると弾道補正がずれて当たらなくなる。
    /// @param type 弾種
    /// @return 重力の大きさ（正の値, m/s^2）
    static float ShellGravityFor(int type) {
        return (SanitizeBulletType(type) == kBulletTypeHeavy) ? kShellGravityHeavy : kShellGravityNormal;
    }

    static constexpr int kBulletTypeNormal = 0; ///< 弾種: 通常弾（1 ダメージ）
    static constexpr int kBulletTypeHeavy = 2;  ///< 弾種: 重量弾（3 ダメージ）
    /// @brief 通常弾に掛かる重力の大きさ(m/s^2)。WaterBullet.cpp の通常時の gravity と揃える
    static constexpr float kShellGravityNormal = 3.0f;
    /// @brief 重量弾に掛かる重力の大きさ(m/s^2)。WaterBullet.cpp の重量弾の gravity と揃える
    static constexpr float kShellGravityHeavy = 6.0f;

    /// @brief 狙点の反復回数。2 回で誤差はコライダー半径より十分小さくなる
    static constexpr int kAimIterations = 2;
    /// @brief 砲弾の色（鉄）
    static constexpr Chaso::Vector4 kShellColor = { 0.25f, 0.25f, 0.28f, 1.0f };

    /// @struct Params
    /// @brief 調整値（シーン JSON に保存し、Inspector で調整する）
    struct Params {
        // --- 探知 ---
        float detectDistance = 60.0f;  ///< この距離まで近づかれたら交戦に入る
        float viewDot = 0.2f;          ///< 視界判定のしきい値（0.2 で前方およそ150度）
        float targetVelSmoothing = 6.0f; ///< 目標の速度推定に掛ける指数平滑の速さ(1/秒)

        // --- 操船 ---
        float cruiseSpeed = 6.0f;        ///< 巡航速度(m/s)
        float engageSpeed = 4.5f;        ///< 交戦中の速度(m/s)
        float turnRateDeg = 35.0f;       ///< 旋回速度(度/秒)。小さいほど「船らしい」
        float preferredDistance = 28.0f; ///< 保ちたい交戦距離(m)。自機を中心にこの半径を回る（旋回半径の 3 倍が下限）
        float patrolRadius = 18.0f;      ///< 巡航で描く円の半径(m)
        float frontArcDeg = 50.0f;       ///< 自機の正面から左右この角度までを持ち場にする(度)。超えたら折り返す
        float recoverTurnMul = 2.5f;     ///< 持ち場の外へ出たときの旋回速度の倍率
        float recoverSpeedMul = 1.8f;    ///< 持ち場の外へ出たときの速力の倍率（自機が止まっているときだけ）

        // --- 砲撃 ---
        float broadsideToleranceDeg = 35.0f; ///< 「横腹を向けた」とみなす角度の許容(度)
        float fireMinDistance = 12.0f;       ///< これより近いと撃たない
        float fireMaxDistance = 45.0f;       ///< これより遠いと撃たない
        float volleyInterval = 0.22f;        ///< 斉射内の発射間隔(秒)
        float reloadDuration = 3.0f;         ///< 再装填(秒)
        float shellSpeed = 22.0f;            ///< 砲弾の初速(m/s)
        float gunOffset = 2.2f;              ///< 船体中心から砲までの横方向の距離(m)
        float gunHeight = 1.2f;              ///< 砲の高さ(m)
        float spreadDeg = 4.0f;              ///< 弾の散り(度)
        float leadFactor = 0.6f;             ///< 未来位置を読む強さ(0=読まない / 1=完全に読む)
        float shellShootRadius = 1.2f;       ///< 自機の弾がこの距離まで来たら砲弾を撃ち落とせる(m)
        float shellScale = 0.3f;             ///< 砲弾の見た目の大きさ
        float shellRadius = 1.0f;            ///< 砲弾の当たり判定の半径(m)

        // --- 時間演出 ---
        float defeatHitStop = 0.12f;      ///< 撃沈の瞬間のヒットストップ(秒)
        float defeatSlowScale = 0.35f;    ///< 撃沈後のスローの倍率
        float defeatSlowDuration = 0.8f;  ///< 撃沈後のスローの長さ(秒)
        float defeatSlowRecover = 0.4f;   ///< スローの最後に等速へ戻していく秒数
        float damageHitStop = 0.02f;      ///< 被弾時のヒットストップ(秒)
        float damageHitStopScale = 0.1f;  ///< 被弾時のヒットストップ中の倍率

        // --- 見た目 ---
        float modelYawOffsetDeg = 0.0f; ///< モデルの向き補正(度)。箱の仮モデルでは 0
    };
    Params p_; ///< 調整値

    /// @brief 調整値の表（保存・読み込み・Inspector で共通に使う）
    /// @details キー名は以前の Serialize で使っていたものと同じ（シーン JSON がこの名前で保存している）。
    /// @return 表
    std::array<TuningTable::Field, 31> TuningFields_() {
        return {{
            {"detectDistance", &p_.detectDistance, 0.5f, 1.0f, 300.0f, "この距離まで近づかれたら交戦に入る(m)"},
            {"viewDot", &p_.viewDot, 0.01f, -1.0f, 1.0f, "視界判定のしきい値（0.2 で前方およそ150度）"},
            {"targetVelSmoothing", &p_.targetVelSmoothing, 0.1f, 0.1f, 30.0f, "目標の速度推定の平滑の速さ(1/秒)"},
            {"cruiseSpeed", &p_.cruiseSpeed, 0.1f, 0.0f, 40.0f, "巡航速度(m/s)"},
            {"engageSpeed", &p_.engageSpeed, 0.1f, 0.0f, 40.0f, "交戦中の速度(m/s)"},
            {"turnRateDeg", &p_.turnRateDeg, 1.0f, kMinTurnRateDeg, 360.0f, "旋回速度(度/秒)"},
            {"preferredDistance", &p_.preferredDistance, 0.5f, 1.0f, 200.0f, "保ちたい交戦距離(m)"},
            {"patrolRadius", &p_.patrolRadius, 0.5f, 1.0f, 200.0f, "巡航で描く円の半径(m)"},
            {"frontArcDeg", &p_.frontArcDeg, 1.0f, kFrontArcMinDeg, kFrontArcMaxDeg, "持ち場にする正面からの角度(度)"},
            {"recoverTurnMul", &p_.recoverTurnMul, 0.05f, 1.0f, 6.0f, "持ち場の外での旋回速度の倍率"},
            {"recoverSpeedMul", &p_.recoverSpeedMul, 0.05f, 1.0f, 4.0f, "持ち場の外での速力の倍率"},
            {"broadsideToleranceDeg", &p_.broadsideToleranceDeg, 1.0f, 1.0f, kMaxBroadsideToleranceDeg,
             "横腹を向けたとみなす角度の許容(度)"},
            {"fireMinDistance", &p_.fireMinDistance, 0.5f, 0.0f, 200.0f, "これより近いと撃たない(m)"},
            {"fireMaxDistance", &p_.fireMaxDistance, 0.5f, 1.0f, 300.0f, "これより遠いと撃たない(m)"},
            {"volleyInterval", &p_.volleyInterval, 0.01f, 0.0f, 3.0f, "斉射内の発射間隔(秒)"},
            {"reloadDuration", &p_.reloadDuration, 0.1f, 0.0f, 30.0f, "再装填(秒)"},
            {"shellSpeed", &p_.shellSpeed, 0.5f, kMinShellSpeed, 200.0f, "砲弾の初速(m/s)"},
            {"gunOffset", &p_.gunOffset, 0.1f, 0.0f, 20.0f, "船体中心から砲までの横方向の距離(m)"},
            {"gunHeight", &p_.gunHeight, 0.1f, -5.0f, 20.0f, "砲の高さ(m)"},
            {"spreadDeg", &p_.spreadDeg, 0.1f, 0.0f, 45.0f, "弾の散り(度)"},
            {"leadFactor", &p_.leadFactor, 0.01f, 0.0f, 1.5f, "未来位置を読む強さ(0=読まない / 1=完全に読む)"},
            {"shellShootRadius", &p_.shellShootRadius, 0.05f, 0.0f, 5.0f, "自機の弾で砲弾を撃ち落とせる距離(m)"},
            {"shellScale", &p_.shellScale, 0.01f, 0.05f, 2.0f, "砲弾の見た目の大きさ"},
            {"shellRadius", &p_.shellRadius, 0.05f, 0.1f, 5.0f, "砲弾の当たり判定の半径(m)"},
            {"defeatHitStop", &p_.defeatHitStop, 0.01f, 0.0f, 1.0f, "撃沈の瞬間のヒットストップ(秒)"},
            {"defeatSlowScale", &p_.defeatSlowScale, 0.01f, 0.01f, 1.0f, "撃沈後のスローの倍率"},
            {"defeatSlowDuration", &p_.defeatSlowDuration, 0.05f, 0.0f, 5.0f, "撃沈後のスローの長さ(秒)"},
            {"defeatSlowRecover", &p_.defeatSlowRecover, 0.05f, 0.0f, 5.0f, "スローから等速へ戻す秒数"},
            {"damageHitStop", &p_.damageHitStop, 0.005f, 0.0f, 0.5f, "被弾時のヒットストップ(秒)"},
            {"damageHitStopScale", &p_.damageHitStopScale, 0.01f, 0.01f, 1.0f, "被弾時のヒットストップ中の倍率（0 にはしない）"},
            {"modelYawOffsetDeg", &p_.modelYawOffsetDeg, 1.0f, -180.0f, 180.0f, "モデルの向き補正(度)"},
        }};
    }

    bool  requireInView_ = true;   ///< プレイヤーの視界内にいるときだけ交戦する
    int   volleyCount_ = 3;        ///< 1 斉射の弾数
    /// @brief 砲弾の種類。0=通常(1ダメージ) / 2=重量弾(3ダメージ)
    /// @warning 1（拡散）は使えない。WaterBullet 側が拡散弾を
    ///          `PlayerBullet` としてしか扱っておらず、`EnemyBullet` で 1 を指定すると
    ///          向きが入らないまま速度ゼロで砲口から落ちる（技術的負債 D-13）。
    ///          誤って設定しても事故らないよう、使う直前に 0 か 2 へ丸めている。
    int   bulletType_ = kBulletTypeNormal;
    bool  debugDraw_ = true;       ///< 交戦円・砲の位置などをギズモ描画する

    // --- 実行時の状態 ---
    StateMachine<ShipEnemyScript> fsm_; ///< 行動段階のステートマシン
    Sense sense_;                       ///< このフレームの位置関係（状態クラスが読む）
    float headingY_ = 0.0f;       ///< 船首方位(rad)。モデル補正を含まない素の向き
    float circleSign_ = 1.0f;     ///< 回り込む向き(+1 / -1)
    Chaso::Vector3 spawnPos_{ 0.0f, 0.0f, 0.0f }; ///< 出現地点（巡航の中心）
    float lastDistance_ = 0.0f;   ///< 直近の目標との距離（ImGui 表示用）
    float lastBearing_ = 0.0f;    ///< 直近の自機正面から見た方位(rad)（ImGui 表示用）

    float frontYaw_ = 0.0f;       ///< 自機の正面の向き(rad)。持ち場の扇の基準
    bool  hasFrontYaw_ = false;   ///< frontYaw_ を一度でも決めたか
    bool  recovering_ = false;    ///< 持ち場の外へ出て、急いで戻っている最中か
    float flipCooldown_ = 0.0f;   ///< 次に回る向きを反転できるまでの残り秒数
    int   forcedTurn_ = 0;        ///< 切り返し中に固定する舵の向き（+1=右 / -1=左 / 0=固定しない）

    std::weak_ptr<Chaso::Entity> cachedTarget_;            ///< 目標（カメラ）のキャッシュ
    Chaso::Vector3 lastTargetPos_{ 0.0f, 0.0f, 0.0f }; ///< 前フレームの目標位置
    Chaso::Vector3 targetVel_{ 0.0f, 0.0f, 0.0f };     ///< 推定した目標の速度
    bool hasLastTarget_ = false;                    ///< lastTargetPos_ が有効か

    /// @brief 砲弾（EnemyBullet）の Object Pool
    /// @details 斉射のたびに砲弾を作っては捨てると生成・破棄のコストが積み重なるため、
    ///          使い終わって非アクティブになった弾を再利用する。以前はここと EnemyAI に
    ///          同じ「非アクティブな弾を探す」処理が書かれていたので EntityPool に集約した。
    EntityPool shellPool_{"EnemyBullet"};
};

// =====================================================================
// 状態クラス
// =====================================================================

/// @brief プレイヤーを見つけるまで、出現地点のまわりを巡航する。探知したら交戦へ
class ShipEnemyScript::PatrolState final : public IState<ShipEnemyScript> {
public:
    /// @brief 探知判定と交戦への遷移
    /// @param owner 船本体
    /// @param machine ステートマシン
    /// @param deltaTime 前フレームからの経過秒数
    void OnUpdate(ShipEnemyScript& owner, StateMachine<ShipEnemyScript>& machine, float deltaTime) override;

    /// @brief 状態名
    /// @return "Patrol"
    const char* Name() const override { return "Patrol"; }
};

/// @brief 横腹を向ける位置へ回り込む。撃てる位置に来たら斉射へ、振り切られたら巡航へ
class ShipEnemyScript::EngageState final : public IState<ShipEnemyScript> {
public:
    /// @brief 射撃可否・離脱の判定と遷移
    /// @param owner 船本体
    /// @param machine ステートマシン
    /// @param deltaTime 前フレームからの経過秒数
    void OnUpdate(ShipEnemyScript& owner, StateMachine<ShipEnemyScript>& machine, float deltaTime) override;

    /// @brief 状態名
    /// @return "Engage"
    const char* Name() const override { return "Engage"; }
};

/// @brief 斉射中（操船は続ける）。volleyInterval ごとに 1 発ずつ撃ち、撃ち切ったら再装填へ
class ShipEnemyScript::FiringState final : public IState<ShipEnemyScript> {
public:
    /// @brief 斉射の弾数と発射タイマーを用意する
    /// @param owner 船本体
    /// @param machine ステートマシン
    void OnEnter(ShipEnemyScript& owner, StateMachine<ShipEnemyScript>& machine) override {
        (void)machine;
        shotsLeft_ = (std::max)(owner.volleyCount_, 1);
        shotTimer_ = 0.0f;
    }

    /// @brief 発射と、再装填への遷移
    /// @param owner 船本体
    /// @param machine ステートマシン
    /// @param deltaTime 前フレームからの経過秒数
    void OnUpdate(ShipEnemyScript& owner, StateMachine<ShipEnemyScript>& machine, float deltaTime) override;

    /// @brief 状態名
    /// @return "Firing"
    const char* Name() const override { return "Firing"; }

    /// @brief この斉射の残り弾数（ImGui 表示用）
    /// @return 残り弾数
    int ShotsLeft() const { return shotsLeft_; }

private:
    int   shotsLeft_ = 0;    ///< この斉射の残り弾数
    float shotTimer_ = 0.0f; ///< 次の 1 発までの残り秒数
};

/// @brief 再装填中。終わったら交戦へ戻る
class ShipEnemyScript::ReloadState final : public IState<ShipEnemyScript> {
public:
    /// @brief 再装填タイマーを始める
    /// @param owner 船本体
    /// @param machine ステートマシン
    void OnEnter(ShipEnemyScript& owner, StateMachine<ShipEnemyScript>& machine) override {
        (void)machine;
        reloadTimer_ = (std::max)(owner.p_.reloadDuration, 0.0f);
    }

    /// @brief 再装填の進行と、交戦への遷移
    /// @param owner 船本体
    /// @param machine ステートマシン
    /// @param deltaTime 前フレームからの経過秒数
    void OnUpdate(ShipEnemyScript& owner, StateMachine<ShipEnemyScript>& machine, float deltaTime) override;

    /// @brief 状態名
    /// @return "Reload"
    const char* Name() const override { return "Reload"; }

    /// @brief 再装填の残り秒数（ImGui 表示用）
    /// @return 残り秒数
    float ReloadTimer() const { return reloadTimer_; }

private:
    float reloadTimer_ = 0.0f; ///< 再装填の残り秒数
};

// ---------------------------------------------------------------------
// 状態クラスの処理（すべての状態クラスが完全型になったあとで定義する）
// ---------------------------------------------------------------------

void ShipEnemyScript::PatrolState::OnUpdate(ShipEnemyScript& owner, StateMachine<ShipEnemyScript>& machine,
                                            float deltaTime) {
    (void)deltaTime;
    const Sense& s = owner.sense_;
    if (s.dist <= owner.p_.detectDistance && owner.IsSeenBy(s.targetTr, s.dx, s.dz, s.dist)) {
        // 回り込む向きは「今の船首から見て旋回量が少ないほう」を選ぶ。
        owner.circleSign_ = owner.ChooseCircleSign(s.tr->position, s.targetTr->position, s.orbitRadius);
        machine.ChangeState<EngageState>();
        Chaso::Log::Print("[ShipEnemyScript] engaging");
    }
}

void ShipEnemyScript::EngageState::OnUpdate(ShipEnemyScript& owner, StateMachine<ShipEnemyScript>& machine,
                                            float deltaTime) {
    (void)deltaTime;
    const Sense& s = owner.sense_;
    if (s.dist > owner.p_.detectDistance * kDisengageMargin) {
        machine.ChangeState<PatrolState>(); // 振り切られた
    } else if (!owner.recovering_ && owner.CanFire(s.dx, s.dz, s.dist)) {
        // 持ち場の外（自機が撃ち返せない位置）からは撃たない
        machine.ChangeState<FiringState>(); // 弾数とタイマーは FiringState::OnEnter で用意する
    }
}

void ShipEnemyScript::FiringState::OnUpdate(ShipEnemyScript& owner, StateMachine<ShipEnemyScript>& machine,
                                            float deltaTime) {
    const Sense& s = owner.sense_;
    // volleyInterval ごとに 1 発ずつ撃ち、撃ち切ったら再装填へ
    shotTimer_ -= deltaTime;
    if (shotTimer_ <= 0.0f) {
        owner.FireShell(s.scene, s.tr, s.targetTr->position);
        shotTimer_ = (std::max)(owner.p_.volleyInterval, 0.0f);
        if (--shotsLeft_ <= 0) {
            machine.ChangeState<ReloadState>(); // 再装填の長さは ReloadState::OnEnter で決める
        }
    }
}

void ShipEnemyScript::ReloadState::OnUpdate(ShipEnemyScript& owner, StateMachine<ShipEnemyScript>& machine,
                                            float deltaTime) {
    (void)owner;
    reloadTimer_ -= deltaTime;
    if (reloadTimer_ <= 0.0f) machine.ChangeState<EngageState>();
}

// ---------------------------------------------------------------------
// 本体の処理のうち、状態クラスの完全型が必要なもの
// ---------------------------------------------------------------------

void ShipEnemyScript::OnCreate() {
    EnemyBaseScript::OnCreate();
    // 船はサメより硬く、沈むまでにも時間がかかる。
    // データ側で指定があればそちらを優先する（D-12）。
    SetDefaultHp(kDefaultHp);
    // 浸水して沈みきるのを見せるぶん長めに取る。
    // hp と同じく、データ側で指定があればそちらを優先する。
    SetDefaultDeathDuration(kDefaultDeathDuration);

    fsm_.ChangeState<PatrolState>();
    fsm_.ApplyPending(*this);
    if (auto* tr = GetComponent<Chaso::TransformComponent>()) {
        spawnPos_ = tr->position;
        headingY_ = tr->rotation.y - p_.modelYawOffsetDeg * kDeg2Rad;
    }
    // 巡航でどちら回りにするかは出現時に一度だけ決める。
    // 毎フレーム選び直すと、境目で左右に迷ってその場で首を振る。
    circleSign_ = (RandomUnit() < 0.5f) ? -1.0f : 1.0f;

    if (Chaso::Entity* self = GetEntity()) {
        self->ClearTag("flooding"); // 前回のプレイで保存されていた場合の消し込み
    }
}

void ShipEnemyScript::OnUpdateAlive(float deltaTime) {
    auto* tr = GetComponent<Chaso::TransformComponent>();
    if (!tr) return;
    if (deltaTime <= 0.0f) return;

    Chaso::Scene* scene = GetScene();
    if (!scene) return;

    Chaso::Entity* target = FindTarget(scene);
    if (!target) return;
    auto* targetTr = target->GetComponent<Chaso::TransformComponent>();
    if (!targetTr) return;

    UpdateTargetVelocity(targetTr->position, deltaTime);

    // --- 目標との位置関係 ---
    const float dx = targetTr->position.x - tr->position.x;
    const float dz = targetTr->position.z - tr->position.z;
    const float dist = std::sqrt(dx * dx + dz * dz);
    lastDistance_ = dist;

    // --- 自機の正面から見た自分の方位 ---
    // 視点を振っても持ち場がぶれないよう、カメラの今の向きではなく
    // 「視点の基準の向き」（RailShooterController が base_yaw_mrad タグで出す）を使う。
    UpdateFrontYaw(target, targetTr);
    const float frontX = std::sin(frontYaw_);
    const float frontZ = std::cos(frontYaw_);
    const float rightX = frontZ;
    const float rightZ = -frontX;
    const float localF = (-dx) * frontX + (-dz) * frontZ; // 自機から見て前方への距離
    const float localR = (-dx) * rightX + (-dz) * rightZ; // 自機から見て右への距離
    const float bearing = std::atan2(localR, localF);     // 正面からの方位(rad, 右が正)
    lastBearing_ = bearing;

    // 持ち場（正面の扇）の外へ出たら recover。境目でばたつかないよう出入りに差をつける
    const float arc = std::clamp(p_.frontArcDeg, kFrontArcMinDeg, kFrontArcMaxDeg) * kDeg2Rad;
    if (!recovering_ && std::fabs(bearing) > arc + kRecoverEnterMarginDeg * kDeg2Rad) {
        recovering_ = true;
    } else if (recovering_ && std::fabs(bearing) < arc) {
        recovering_ = false;
    }

    // 交戦時に回る円の半径。旋回半径に比べて小さすぎると円に乗れず暴れるので下限を設ける
    const float orbitRadius = EngageRadius();

    // --- 行動段階の更新（遷移先は各状態クラスが決める） ---
    sense_.scene = scene;
    sense_.tr = tr;
    sense_.targetTr = targetTr;
    sense_.dx = dx;
    sense_.dz = dz;
    sense_.dist = dist;
    sense_.orbitRadius = orbitRadius;
    fsm_.Update(*this, deltaTime);
    // このフレーム限りのポインタを持ち越さない
    sense_.scene = nullptr;
    sense_.tr = nullptr;
    sense_.targetTr = nullptr;

    // --- 操船（どの状態でも動き続ける。止まる船は的でしかない） ---
    // fsm_.Update は予約された遷移を反映してから戻るので、ここでは遷移後の状態を見る（以前の switch と同じ）
    const bool engaged = !fsm_.IsIn<PatrolState>();
    const Chaso::Vector3 center = engaged ? targetTr->position : spawnPos_;
    const float radius = engaged ? orbitRadius : p_.patrolRadius;
    float speed = engaged ? p_.engageSpeed : p_.cruiseSpeed;
    float turnMul = 1.0f;

    Chaso::Vector3 desired = OrbitDirection(tr->position, center, radius, circleSign_);

    if (engaged) {
        // 正面の扇の端まで来たら回る向きを反転する（＝扇の中を往復する）。
        // 「今の回り方で方位がさらに外へ開いていくか」で判定するので、
        // 扇の外にいる場合も、正面へ戻る向きに自然と揃う。
        flipCooldown_ -= deltaTime;
        const float vF = desired.x * frontX + desired.z * frontZ;
        const float vR = desired.x * rightX + desired.z * rightZ;
        const float bearingRate = localF * vR - localR * vF; // 方位の増える向き（符号だけ使う）
        const bool openingOut = (bearing > arc && bearingRate > 0.0f) ||
                                (bearing < -arc && bearingRate < 0.0f);
        if (flipCooldown_ <= 0.0f && openingOut) {
            circleSign_ = -circleSign_;
            desired = OrbitDirection(tr->position, center, radius, circleSign_);
            flipCooldown_ = kFlipCooldown;
            // 円の上にいるなら外側へ大回りで切り返す（内側へ切ると自機へ突っ込んで射程を割る）。
            // 円から大きく外れているときは、素直に近いほうへ回す。
            if (std::fabs(dist - radius) < radius * kForcedTurnBand) {
                const float shipRX = std::cos(headingY_); // 船の右舷方向
                const float shipRZ = -std::sin(headingY_);
                const float side = shipRX * dx + shipRZ * dz; // 正なら自機は右舷側
                forcedTurn_ = (side > 0.0f) ? -1 : 1;           // 自機と反対側へ舵を切る
            } else {
                forcedTurn_ = 0;
            }
        }

        // 持ち場の外では急いで戻る。レール移動中（自機が動いている）は追わない：
        // 振り切られた砲艦が脅威でなくなるのは意図どおり。
        if (recovering_) {
            turnMul = (std::max)(p_.recoverTurnMul, 1.0f);
            const float targetSpeed = std::sqrt(targetVel_.x * targetVel_.x + targetVel_.z * targetVel_.z);
            if (targetSpeed < kTargetStillSpeed) speed *= (std::max)(p_.recoverSpeedMul, 1.0f);
        }
    } else {
        forcedTurn_ = 0;
    }

    SteerTowards(desired, deltaTime, turnMul);

    // 船首方向にだけ進む（真横へは動けない）
    const float fx = std::sin(headingY_);
    const float fz = std::cos(headingY_);
    tr->position.x += fx * speed * deltaTime;
    tr->position.z += fz * speed * deltaTime;
    // Y と pitch / roll には触らない（BuoyancyScript の担当）
    tr->rotation.y = headingY_ + p_.modelYawOffsetDeg * kDeg2Rad;
}

#if RC_ENABLE_IMGUI
void ShipEnemyScript::OnImGui() {
    EnemyBaseScript::OnImGui();
    ImGui::Text("State: %s  dist %.1fm", fsm_.CurrentName(), lastDistance_);
    ImGui::Text("Heading: %.0f deg   Circle: %s",
                headingY_ / kDeg2Rad, circleSign_ > 0.0f ? "CW" : "CCW");
    if (const FiringState* firing = fsm_.As<FiringState>()) ImGui::Text("Shots left: %d", firing->ShotsLeft());
    if (const ReloadState* reload = fsm_.As<ReloadState>()) ImGui::Text("Reload: %.2fs", reload->ReloadTimer());
    ImGui::Text("Target vel: (%.1f, %.1f, %.1f)", targetVel_.x, targetVel_.y, targetVel_.z);
    ImGui::Text("Bearing: %.0f deg  %s  (orbit r %.1fm)", lastBearing_ / kDeg2Rad,
                recovering_ ? "RECOVER" : "in arc", EngageRadius());

    ImGui::Separator();
    // float の調整値は表からまとめて出す（探知・操船・砲撃・時間演出・見た目）
    TuningTable::Draw(TuningFields_(), "ShipEnemy");

    // float 以外の設定
    ImGui::Checkbox("Require In View", &requireInView_);
    ImGui::DragInt("Volley Count", &volleyCount_, 1, 1, kMaxVolleyCount);
    // 拡散(1)は EnemyBullet では機能しないので選ばせない（D-13）
    {
        static const char* kShellLabels[] = { "normal (1 dmg)", "heavy (3 dmg)" };
        int sel = (SanitizeBulletType(bulletType_) == kBulletTypeHeavy) ? 1 : 0;
        if (ImGui::Combo("Shell Type", &sel, kShellLabels, IM_ARRAYSIZE(kShellLabels))) {
            bulletType_ = (sel == 1) ? kBulletTypeHeavy : kBulletTypeNormal;
        }
        ImGui::SameLine();
        ImGui::Text("(g=%.1f)", ShellGravityFor(bulletType_));
    }
    ImGui::Checkbox("Debug Draw", &debugDraw_);

    // 実際にどれくらいの手数になるかの目安。
    // プレイヤーには 1 秒の無敵時間があるので、斉射の 2 発目以降は
    // ほぼ当たっても入らない。volleyCount は圧のかけ方であって
    // ダメージ量ではない、という点に注意。
    const float cycle = static_cast<float>((std::max)(volleyCount_, 1)) * p_.volleyInterval
                      + (std::max)(p_.reloadDuration, 0.0f);
    if (cycle > 0.0f) {
        ImGui::Separator();
        ImGui::Text("斉射サイクル %.2fs（プレイヤー無敵 1.0s のため実効は 1 サイクル 1 ダメージ）", cycle);
    }
}
#endif

REGISTER_SCRIPT(ShipEnemyScript)
