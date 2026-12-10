#include "ECS/ScriptableEntity.h"
#include "ECS/ScriptRegistry.h"
#include "ECS/TransformComponent.h"
#include "ECS/RigidbodyComponent.h"
#include "ECS/WaterComponent.h"
#include "Common/Math/MathUtils.h"
#include "Common/Log/Log.h"
#include "Scene.h"
#include "RenderCommon.h"
#include "Game/Framework/TuningTable.h"
#include <cmath>
#include <algorithm>
#include <array>
#include <optional>

#if RC_ENABLE_IMGUI
#include "imgui/imgui.h"
#endif

// =====================================================================
// C-01 / C-02: 浮力シミュレーション
// =====================================================================
// C-01（交差判定）: 物体の底面が水面より下にあるか、どれだけ沈んでいるかを
//                   Chaso::SampleWaterWaveHeight（GPU で計算した水面の高さマップ）で判定する。
// C-02（浮力挙動）: 沈み込み率に比例した上向きの加速度を与え、
//                   重力とつり合う深さで浮くようにする。
//
// 設計の要点
// ----------
// ・「密度比 densityRatio」を入力にした。物体密度 ÷ 水の密度。
//   アルキメデスの原理より、浮力加速度 = (g / densityRatio) × 沈み込み率。
//   つり合うのは 沈み込み率 == densityRatio のときなので、
//   densityRatio = 0.4 と書けば「4割沈んで浮く」と読める。
//   加速度をそのまま数値で持つより、見た目から逆算しやすい。
// ・4点サンプル（前後左右）にすると水面の傾きが取れるので、
//   船（T-15）が波で傾く表現に使える。1点サンプルなら上下だけ。
// ・水の抵抗は「線形（速度に比例）」と「2乗（速度の2乗に比例）」の2本立て。
//   最初は線形だけにしていたが、それだと**高いところから落としたときに深く潜り、
//   戻ってくるのがひどく遅くなる**（12m 落下で 3.9m 余分に沈み、水面へ戻るまで 6.2 秒。
//   落下高さを上げるほど悪化する）。実際の水の抵抗は速度の2乗に比例するので、
//   速く突っ込むほど急激に減速して**あまり深く潜らない**のが正しい。
//   2乗抵抗を入れると 12m 落下でも余分な沈み込みは 0.4m、水面復帰は 1.4 秒になり、
//   さらに落下高さをいくら上げても潜る深さがほとんど増えなくなる。
//   役割分担：quadraticDrag = 着水時にどれだけ潜るか
//             linearDrag    = そのあと何回ぷかぷか跳ねてから収まるか
// ・浮き沈みの「周期」は物体のサイズと密度で決まる（T = 2π√(densityRatio × 全高 / g)）。
//   跳ね返りが遅いと感じたら密度を下げるか物体を小さくする。ImGui に周期と
//   減衰比を表示しているので、それを見ながら合わせるのが早い。
// ・水面の高さは描画と同じ GPU の式（WaterWaves.hlsli）から作った高さマップを読む。
//   障害物（岩）の反射波・内側を平らに潰すマスク・FFT オーシャンも描画と同じものが入っている。
//   GPU の完了を待たないので、読める水面は数フレーム前のもの。

namespace {

// ---------------------------------------------------------------------
// 浮かべる物体の「体」（ポリモーフィズム / Strategy）
// ---------------------------------------------------------------------
// 浮力の計算そのものは同じだが、
//   ・速度をどこに持つか（Rigidbody の velocity か、このスクリプトの自前の速度か）
//   ・重力を誰が掛けるか（Rigidbody が掛けているなら二重に掛けない）
//   ・位置の積分を誰がするか（Rigidbody が積分するなら二重に足さない）
// の 3 点が「Rigidbody があるかどうか」で変わる。以前は OnUpdate の中で rb の有無と
// フラグを毎回 if で見ていたので、この違いを体のクラスにまとめ、浮力の計算側は
// どちらの体かを知らずに Velocity() / AppliesGravity() / IntegratesPosition() を呼ぶだけにした。

/// @brief 浮力を受ける物体の、速度の持ち方と物理の担当範囲
class BuoyantBody {
public:
    virtual ~BuoyantBody() = default;

    /// @brief 浮力・抵抗を加える速度
    /// @return 速度への参照
    virtual Chaso::Vector3& Velocity() = 0;

    /// @brief 体の側がすでに重力を掛けているか
    /// @return 掛けているなら true（浮力の計算側では重力を足さない）
    virtual bool AppliesGravity() const = 0;

    /// @brief 体の側が速度から位置を積分してくれるか
    /// @return 積分してくれるなら true（浮力の計算側では位置を動かさない）
    virtual bool IntegratesPosition() const = 0;
};

/// @brief RigidbodyComponent を持つ物体
class RigidbodyBuoyantBody final : public BuoyantBody {
public:
    /// @brief 対象の Rigidbody を指定して作る
    /// @param rb 対象の Rigidbody（このオブジェクトより長く生きていること）
    explicit RigidbodyBuoyantBody(Chaso::RigidbodyComponent& rb) : rb_(rb) {}

    /// @brief Rigidbody の速度
    /// @return rb.velocity
    Chaso::Vector3& Velocity() override { return rb_.velocity; }

    /// @brief RigidbodyComponent::Update() は enabled かつ非 kinematic かつ useGravity のときだけ重力を積む
    /// @return その条件をそのまま写した値
    bool AppliesGravity() const override {
        return rb_.useGravity && !rb_.isKinematic && rb_.IsEnabled();
    }

    /// @brief isKinematic または enabled=false の Rigidbody は Update() 自体を早期 return する
    /// @return Rigidbody が積分してくれるなら true
    bool IntegratesPosition() const override { return !rb_.isKinematic && rb_.IsEnabled(); }

private:
    Chaso::RigidbodyComponent& rb_; ///< 対象の Rigidbody
};

/// @brief Rigidbody を持たない物体（速度はスクリプトが自前で持ち、重力も積分も自分で行う）
class SelfBuoyantBody final : public BuoyantBody {
public:
    /// @brief 自前の速度を指定して作る
    /// @param velocity スクリプトが持つ速度（このオブジェクトより長く生きていること）
    explicit SelfBuoyantBody(Chaso::Vector3& velocity) : velocity_(velocity) {}

    /// @brief 自前の速度
    /// @return 速度への参照
    Chaso::Vector3& Velocity() override { return velocity_; }

    /// @brief 誰も重力を掛けていない
    /// @return 常に false
    bool AppliesGravity() const override { return false; }

    /// @brief 誰も積分してくれない
    /// @return 常に false
    bool IntegratesPosition() const override { return false; }

private:
    Chaso::Vector3& velocity_; ///< スクリプトが持つ速度
};

} // namespace

/// @brief 水面との交差判定と浮力・水の抵抗で物体を浮かせ、水面の傾きに合わせて姿勢を傾けるスクリプト
/// @details 撃沈された船は `flooding` タグで実効密度を上げて沈める（T-15）。
class BuoyancyScript : public Chaso::ScriptableEntity {
private:
    /// @struct Params
    /// @brief 調整値（シーン JSON に保存し、Inspector で調整する）
    struct Params {
        // --- C-01: 交差判定 ---
        float halfHeight = 1.0f;          ///< 物体の中心から底面までの距離(m)。喫水の基準
        float sampleRadius = 1.0f;        ///< 前後サンプルの距離(m)。船なら船体の長さの半分
        /// @brief 左右サンプルの距離(m)。0 なら sampleRadius と同じ
        /// @details 船のように前後に長い物体では、前後と左右で長さが違う。
        ///          同じ距離で取ると細い船体でも横揺れが縦揺れと同じ大きさで出てしまう。
        float sampleRadiusSide = 0.0f;

        // --- C-02: 浮力 ---
        float gravity = 9.81f;            ///< 重力加速度(m/s^2)
        float densityRatio = 0.45f;       ///< 物体密度 ÷ 水の密度。1.0 以上で沈む
        float linearDrag = 5.5f;          ///< 水中での速度減衰(1/s)。粘性ぶん。跳ねる回数を決める
        float quadraticDrag = 1.0f;       ///< 速度の2乗に比例する抵抗(1/m)。着水の潜り込み量を決める
        float maxRiseSpeed = 8.0f;        ///< 浮き上がり速度の上限(m/s)。跳ね上がり防止
        float maxSinkSpeedRatio = 4.0f;   ///< 沈む速さの上限（浮き上がり速度の上限に対する倍率）

        // --- 浸水（T-15: 撃沈された船を沈める） ---
        float floodedDensityRatio = 1.35f; ///< 浸水しきったときの実効密度比。1.0 を超えると沈む
        float floodDuration = 2.5f;        ///< 浸水が進みきる（また引ききる）までの時間(秒)

        // --- 傾き ---
        float tiltSharpness = 5.0f;       ///< 傾き追従の速さ。大きいほど機敏
        float maxTiltDeg = 18.0f;         ///< 傾きの上限(度)
        float pitchSign = -1.0f;          ///< pitch の符号。逆に傾いて見えたら反転する
        float rollSign = 1.0f;            ///< roll の符号。同上
    };
    Params p_; ///< 調整値

    /// @brief 調整値の表（保存・読み込み・Inspector で共通に使う）
    /// @details Inspector で見出しごとに分けて並べるため、並びは kIntersectFieldEnd などの区切りと合わせる。
    /// @return 表
    std::array<TuningTable::Field, 15> TuningFields_() {
        return {{
            // C-01: 交差判定
            {"halfHeight", &p_.halfHeight, 0.05f, 0.01f, 50.0f, "物体の中心から底面までの距離(m)"},
            {"sampleRadius", &p_.sampleRadius, 0.05f, 0.0f, 50.0f, "前後サンプルの距離(m)"},
            {"sampleRadiusSide", &p_.sampleRadiusSide, 0.05f, 0.0f, 50.0f, "左右サンプルの距離(m)。0 なら前後と同じ"},
            // C-02: 浮力
            {"gravity", &p_.gravity, 0.05f, 0.0f, 30.0f, nullptr},
            {"densityRatio", &p_.densityRatio, 0.01f, 0.05f, 1.5f, "物体密度 ÷ 水の密度。1.0 以上で沈む"},
            {"linearDrag", &p_.linearDrag, 0.05f, 0.0f, 20.0f, "跳ねる回数を決める"},
            {"quadraticDrag", &p_.quadraticDrag, 0.05f, 0.0f, 20.0f, "着水の潜り込み量を決める"},
            {"maxRiseSpeed", &p_.maxRiseSpeed, 0.1f, 0.1f, 50.0f, "浮き上がり速度の上限(m/s)"},
            {"maxSinkSpeedRatio", &p_.maxSinkSpeedRatio, 0.1f, 0.1f, 20.0f, "沈む速さの上限（浮き上がり上限に対する倍率）"},
            // 浸水
            {"floodedDensityRatio", &p_.floodedDensityRatio, 0.01f, 0.5f, 3.0f, "浸水しきったときの実効密度比"},
            {"floodDuration", &p_.floodDuration, 0.05f, 0.0f, 20.0f, "浸水が進みきるまでの時間(秒)"},
            // 傾き
            {"tiltSharpness", &p_.tiltSharpness, 0.1f, 0.1f, 30.0f, "傾き追従の速さ"},
            {"maxTiltDeg", &p_.maxTiltDeg, 0.5f, 0.0f, 80.0f, "傾きの上限(度)"},
            {"pitchSign", &p_.pitchSign, 1.0f, -1.0f, 1.0f, nullptr},
            {"rollSign", &p_.rollSign, 1.0f, -1.0f, 1.0f, nullptr},
        }};
    }

    // --- 調整値の表の区切り（Inspector で見出しごとに分けて並べる） ---
    static constexpr size_t kIntersectFieldEnd = 3; ///< C-01 交差判定の項目の終わり（この添字の手前まで）
    static constexpr size_t kBuoyancyFieldEnd = 9;  ///< C-02 浮力の項目の終わり
    static constexpr size_t kFloodFieldEnd = 11;    ///< 浸水の項目の終わり（残りは傾き）

    bool  useFourSamples_ = true;  ///< 4点サンプル（水面の傾きを取る）
    bool  alignToSurface_ = true;  ///< 水面の傾きに合わせて姿勢を傾ける
    bool  debugDraw_ = true;       ///< サンプル点と水面線をギズモ描画する

    /// @brief RigidbodyComponent が内部で使っている重力加速度（固定値）
    static constexpr float kRigidbodyGravity = 9.81f;
    static constexpr int kSampleCount = 4;              ///< 水面のサンプル点の数（前後左右）
    static constexpr float kSampleAverage = 0.25f;      ///< 4 点のサンプルを平均する係数（1/4）
    static constexpr float kMinDenominator = 1e-3f;     ///< 割り算の分母・長さの下限（0 除算防止）
    static constexpr float kMinOmega = 1e-4f;           ///< これ以下の角振動数は周期・減衰比を計算しない
    static constexpr float kPi = 3.14159265f;           ///< 円周率
    static constexpr float kTwoPi = 6.28318531f;        ///< 2π（角振動数から周期を求める）
    static constexpr float kHalfTurnDeg = 180.0f;       ///< π ラジアンに当たる度数（度→ラジアン変換）
    static constexpr float kPercent = 100.0f;           ///< 割合を百分率に直す係数
    static constexpr float kZetaBouncy = 0.15f;         ///< 減衰比がこれ未満なら「跳ね続ける」と表示する
    static constexpr float kZetaTarget = 0.55f;         ///< 減衰比がこれ未満なら「2〜3回跳ねて収まる」と表示する
    static constexpr float kZetaCritical = 1.0f;        ///< 臨界減衰（これ以上は跳ねずに戻る）
    static constexpr Chaso::Vector4 kWaterLineColor = { 0.2f, 0.7f, 1.0f, 1.0f }; ///< 水面サンプル点・喫水線の色
    static constexpr Chaso::Vector4 kBottomColor    = { 1.0f, 0.4f, 0.2f, 1.0f }; ///< 底面の色
    static constexpr float kSamplePointRadius = 0.15f;  ///< 水面サンプル点の球の半径
    static constexpr int kSamplePointSegments = 8;      ///< 水面サンプル点の球の分割数
    static constexpr float kMarkerRadius = 0.2f;        ///< 喫水点・底面点の球の半径
    static constexpr int kMarkerSegments = 10;          ///< 喫水点・底面点の球の分割数

private:
    Chaso::Vector3 velocity_{0.0f, 0.0f, 0.0f}; ///< Rigidbody が無い場合の自前速度
    bool  wasInWater_ = false;               ///< 前フレームに水に触れていたか
    float submergence_ = 0.0f;               ///< 直近の沈み込み率(0..1)。デバッグ表示用
    float waterHeight_ = 0.0f;               ///< 直近の水面高さ。デバッグ表示用
    float floodProgress_ = 0.0f;             ///< 浸水の進み具合(0..1)
    float effectiveDensity_ = 0.45f;         ///< 直近の実効密度比。デバッグ表示用
    float waterBaseY_ = 0.0f;                ///< 静水面の高さ（水面エンティティのワールド Y）
    bool  hasWater_ = false;

    /// @brief シーン内の WaterComponent を探して静水面の高さを取り込む
    /// @details 水面は 1 枚しか無い前提で最初に見つかったものを使う。
    ///          毎フレーム呼ぶのは、水面エンティティが動かされうるため。
    ///          エンティティ数は多くないので線形探索で十分。
    void RefreshWaterParams() {
        hasWater_ = false;
        Chaso::Scene* scene = GetScene();
        if (!scene) return;

        for (auto& e : scene->GetEntities()) {
            if (!e || !e->IsActive()) continue;
            auto* water = e->GetComponent<Chaso::WaterComponent>();
            if (!water) continue;
            auto* tr = e->GetComponent<Chaso::TransformComponent>();

            // 水面メッシュのワールド Y が静水面。波の高さはそこからの変位として GPU から読む
            waterBaseY_ = tr ? tr->position.y : 0.0f;
            hasWater_ = true;
            break;
        }
    }

    /// @brief 指定 XZ の水面高さ（描画と同じ GPU の水面）
    /// @param x 調べるワールド X 座標
    /// @param z 調べるワールド Z 座標
    /// @return その地点の水面の高さ（ワールド Y）
    float SampleWater(float x, float z) const {
        return waterBaseY_ + Chaso::SampleWaterWaveHeight(x, z);
    }

protected:
    /// @brief 浮力の設定を JSON に書き出す
    /// @return 交差判定・浮力・浸水・傾きの各パラメータを格納した JSON
    nlohmann::json Serialize() override {
        nlohmann::json j;
        j["useFourSamples"] = useFourSamples_;
        j["alignToSurface"] = alignToSurface_;
        j["debugDraw"] = debugDraw_;
        TuningTable::Save(j, TuningFields_());
        return j;
    }

    /// @brief JSON から浮力の設定を読み込む
    /// @param j 読み込み元の JSON（存在するキーだけ反映する）
    void Deserialize(const nlohmann::json& j) override {
        TuningTable::Load(j, TuningFields_());
        // 負の値が入ると std::clamp の lo > hi になり未定義動作なので、読み込んだ値の下限を切る
        if (j.contains("sampleRadiusSide")) p_.sampleRadiusSide = (std::max)(p_.sampleRadiusSide, 0.0f);
        if (j.contains("maxRiseSpeed")) p_.maxRiseSpeed = (std::max)(p_.maxRiseSpeed, 0.0f);
        if (j.contains("floodDuration")) p_.floodDuration = (std::max)(p_.floodDuration, 0.0f);
        if (j.contains("useFourSamples")) useFourSamples_ = j["useFourSamples"].get<bool>();
        if (j.contains("alignToSurface")) alignToSurface_ = j["alignToSurface"].get<bool>();
        if (j.contains("debugDraw")) debugDraw_ = j["debugDraw"].get<bool>();
    }

    /// @brief 水面の波パラメータを取り込み、ランタイム専用タグを消す
    void OnCreate() override {
        RefreshWaterParams();
        if (!hasWater_) {
            Chaso::Log::Print("[BuoyancyScript] WaterComponent が見つかりません。浮力は無効になります。");
        }
        // ランタイム専用タグの消し込み。
        // reset_motion は次の Update で必ず消えるが、その 1 フレームのあいだに
        // シーンを保存すると JSON へ焼き付く。実害は無いが差分が汚れるので、
        // 他のスクリプトと同じく OnCreate でも落としておく。
        if (auto* self = GetEntity()) {
            self->ClearTag("reset_motion");
        }
        // 重力の扱いについて：
        // RigidbodyComponent::Update() は useGravity が立っていれば毎フレーム
        // 重力を積む。ここで rb->useGravity を false に書き換えてしまうと、
        // その値は RigidbodyComponent::Serialize() でシーン JSON に焼き付き、
        // 後からこのスクリプトを外すと無重力の物体が残ってしまう。
        // なので Rigidbody 側の設定は触らず、「相手が重力を掛けているなら
        // こちらは掛けない」と毎フレーム判断する（OnUpdate 参照）。
    }

    /// @brief 水面との交差判定・浮力と抵抗による速度更新・位置の積分・水面の傾きへの姿勢追従を行う
    /// @param deltaTime 前フレームからの経過時間（秒）。0 以下ならタグの消去と速度リセットだけ行う
    void OnUpdate(float deltaTime) override {
        // パルス的なタグは早期 return より前で消す。
        // 下の guard の後ろに置くと、エディタで一時停止した瞬間（deltaTime=0）に
        // water_entered が立ったまま固定され、再開時に他スクリプトが二重に反応する。
        if (auto* self = GetEntity()) {
            self->ClearTag("water_entered");
            self->ClearTag("water_exited");

            // 動作確認用: 速度をゼロに戻す。
            // 落下させて挙動を測るとき、前回の上下動の速度が残っていると
            // 同じ高さから落としても結果がばらつき、「落下高さを変えても
            // 復帰時間が変わらない」ことを示せない。撮影モードから立てる。
            if (self->GetTagInt("reset_motion", 0) != 0) {
                self->ClearTag("reset_motion");
                velocity_ = {0.0f, 0.0f, 0.0f};
                if (auto* rb = GetComponent<Chaso::RigidbodyComponent>()) {
                    rb->velocity = {0.0f, 0.0f, 0.0f};
                }
            }
        }

        if (deltaTime <= 0.0f) return;

        auto* tr = GetComponent<Chaso::TransformComponent>();
        if (!tr) return;

        RefreshWaterParams();
        if (!hasWater_) return;

        // -------------------------------------------------------------
        // C-01: 水面との交差判定
        // -------------------------------------------------------------
        const float centerH = SampleWater(tr->position.x, tr->position.z);
        waterHeight_ = centerH;

        float surfaceH = centerH;
        float hF = centerH, hB = centerH, hR = centerH, hL = centerH;
        const float sideRadius = (p_.sampleRadiusSide > 0.0f) ? p_.sampleRadiusSide : p_.sampleRadius;
        if (useFourSamples_ && p_.sampleRadius > 0.0f) {
            // サンプル点はエンティティの向き（yaw）に合わせて回す。
            // 世界軸のまま取ると、船（T-15）のように向きが変わる物体では
            // 前後の傾きが左右の傾きとして出てしまい、船体と波の関係が合わない。
            // 向きが変わらない箱やブイでは yaw = 0 なので従来と同じ結果になる。
            const float cy = std::cos(tr->rotation.y);
            const float sy = std::sin(tr->rotation.y);
            const float fwdX = sy * p_.sampleRadius,  fwdZ = cy * p_.sampleRadius;  // 船首方向
            const float rgtX = cy * sideRadius,    rgtZ = -sy * sideRadius;   // 右舷方向

            hF = SampleWater(tr->position.x + fwdX, tr->position.z + fwdZ);
            hB = SampleWater(tr->position.x - fwdX, tr->position.z - fwdZ);
            hR = SampleWater(tr->position.x + rgtX, tr->position.z + rgtZ);
            hL = SampleWater(tr->position.x - rgtX, tr->position.z - rgtZ);
            // 4点の平均を喫水の基準にする。1点だと波の山谷を拾って
            // 物体が細かく上下し、船体サイズより短い波で暴れてしまう。
            surfaceH = (hF + hB + hR + hL) * kSampleAverage;
            waterHeight_ = surfaceH;
        }

        const float fullHeight = (std::max)(p_.halfHeight * 2.0f, kMinDenominator);
        const float bottomY = tr->position.y - p_.halfHeight;
        // 沈み込み量：底面から水面までの距離を物体の高さでクランプ
        const float depth = std::clamp(surfaceH - bottomY, 0.0f, fullHeight);
        submergence_ = depth / fullHeight;

        const bool inWater = (submergence_ > 0.0f);
        // クリアは OnUpdate 冒頭で済んでいる。ここでは状態が変わった瞬間だけ立てる。
        if (inWater != wasInWater_) {
            // 着水／離水の瞬間を他のスクリプトへ知らせる（水しぶきや SE 用）
            GetEntity()->SetTag("in_water", inWater ? 1 : 0);
            GetEntity()->SetTag(inWater ? "water_entered" : "water_exited", 1);
            wasInWater_ = inWater;
        }

        // -------------------------------------------------------------
        // C-02: 沈み込み量に応じた浮力
        // -------------------------------------------------------------
        // アルキメデス：浮力 = ρ_water × g × V_沈 なので、
        // 加速度に直すと (ρ_water / ρ_object) × g × 沈み込み率
        //             = (g / densityRatio) × 沈み込み率
        // 速度の持ち方・重力と積分の担当は「体」のクラスに任せる（Rigidbody の有無で切り替え）
        auto* rb = GetComponent<Chaso::RigidbodyComponent>();
        SelfBuoyantBody selfBody(velocity_);
        std::optional<RigidbodyBuoyantBody> rbBody;
        if (rb) rbBody.emplace(*rb);
        BuoyantBody& body = rbBody ? static_cast<BuoyantBody&>(*rbBody)
                                   : static_cast<BuoyantBody&>(selfBody);
        Chaso::Vector3& vel = body.Velocity();

        // Rigidbody が既に重力を積んでいるなら、こちらは浮力ぶんだけを足す。
        // 両方が重力を掛けると 2G になってしまう。
        const bool rbAppliesGravity = body.AppliesGravity();

        // 実際に掛かっている重力の大きさ。RigidbodyComponent の重力は
        // -9.81 固定なので、そちらに任せる場合は同じ値で浮力を計算しないと
        // 「densityRatio の割合だけ沈む」という関係が崩れる。
        const float effectiveGravity = rbAppliesGravity ? kRigidbodyGravity : p_.gravity;

        // 浸水（T-15: 撃沈された船）。`flooding` タグが立っている間、実効密度比を
        // floodedDensityRatio へ寄せていく。1.0 を超えると浮力より重力が勝って沈む。
        //
        // densityRatio そのものを書き換えないのは、それが「設定値」だから。
        // スクリプトが他人の（あるいは自分の）設定値を書き換えると
        // シリアライズ経由でシーンデータに焼き付き、あとからスクリプトを外しても
        // 沈んだままの物体が残る（D-09 で踏んだのと同じ形の事故）。
        // 状態は実効値だけを動かし、設定値は触らない。
        {
            const bool flooding =
                GetEntity() && GetEntity()->GetTagInt("flooding", 0) != 0;
            const float step = (p_.floodDuration > kMinDenominator) ? (deltaTime / p_.floodDuration) : 1.0f;
            floodProgress_ = std::clamp(floodProgress_ + (flooding ? step : -step), 0.0f, 1.0f);
        }
        effectiveDensity_ = Chaso::Lerp(p_.densityRatio, p_.floodedDensityRatio, floodProgress_);

        const float ratio = (std::max)(effectiveDensity_, kMinDenominator);
        const float buoyAccel = (effectiveGravity / ratio) * submergence_;
        const float netAccel = buoyAccel - (rbAppliesGravity ? 0.0f : p_.gravity);

        vel.y += netAccel * deltaTime;

        // 水中では抵抗で減速させる。陰的に解くと dt が大きくても発散しない
        // （明示的に vel *= (1 - k*dt) だと k*dt > 1 で符号が反転する）。
        // 負の drag は damp が発散・符号反転するので使用時に下限を切る。
        if (submergence_ > 0.0f) {
            // ① 線形抵抗（粘性）: 跳ねる回数＝収まるまでの時間を決める
            const float k = (std::max)(p_.linearDrag, 0.0f) * submergence_;
            float damp = 1.0f / (1.0f + k * deltaTime);

            // ② 2乗抵抗（圧力抗力）: 着水時にどれだけ潜るかを決める。
            //    速いほど強く効くので、高いところから落ちても深く潜らない。
            //    速度の大きさは 3 成分から取る（横方向の突っ込みにも効かせる）。
            const float q = (std::max)(p_.quadraticDrag, 0.0f) * submergence_;
            if (q > 0.0f) {
                const float speed = Chaso::Length(vel);
                damp *= 1.0f / (1.0f + q * speed * deltaTime);
            }

            vel.x *= damp;
            vel.y *= damp;
            vel.z *= damp;
        }
        // 浮き上がりの上限（深く沈めてから離したときの打ち上げを抑える）
        // ImGui の DragFloat は Ctrl+クリックで範囲外の値を打ち込めるため、
        // std::clamp の lo > hi（＝未定義動作）を防ぐために使用時に下限を切る。
        const float riseLimit = (std::max)(p_.maxRiseSpeed, 0.0f);
        vel.y = std::clamp(vel.y, -riseLimit * p_.maxSinkSpeedRatio, riseLimit);

        // Rigidbody が速度を積分してくれる場合は位置更新を任せる。
        // 二重に足すと速度が 2 倍で効いてしまう。
        // isKinematic または enabled=false の Rigidbody は Update() 自体を
        // 早期 return するので、その場合はこちらで積分する
        // （そうしないと一切動かない）。
        const bool integrateHere = !body.IntegratesPosition();
        if (integrateHere) {
            tr->position.x += vel.x * deltaTime;
            tr->position.y += vel.y * deltaTime;
            tr->position.z += vel.z * deltaTime;
        }

        // -------------------------------------------------------------
        // 水面の傾きに姿勢を合わせる
        // -------------------------------------------------------------
        if (alignToSurface_ && useFourSamples_ && p_.sampleRadius > 0.0f && submergence_ > 0.0f) {
            const float spanFwd = p_.sampleRadius * 2.0f;
            const float spanSide = (std::max)(sideRadius * 2.0f, kMinDenominator);
            // 負値が入ると std::clamp の lo > hi になるため下限を切る
            const float maxTilt = (std::max)(p_.maxTiltDeg, 0.0f) * kPi / kHalfTurnDeg;

            // 前後の高さ差 → pitch、左右の高さ差 → roll。
            // 傾きの分母はそれぞれのサンプル間隔にする（船体が細いほど横揺れは大きい）。
            float pitch = p_.pitchSign * std::atan2(hF - hB, spanFwd);
            float roll  = p_.rollSign  * std::atan2(hR - hL, spanSide);
            pitch = std::clamp(pitch, -maxTilt, maxTilt);
            roll  = std::clamp(roll,  -maxTilt, maxTilt);

            // 沈み込みが浅いほど傾きの影響も薄い
            pitch *= submergence_;
            roll  *= submergence_;

            // 指数平滑（フレームレートに依存しない補間）
            const float t = Chaso::ExpSmoothingFactor(p_.tiltSharpness, deltaTime);
            tr->rotation.x = Chaso::Lerp(tr->rotation.x, pitch, t);
            tr->rotation.z = Chaso::Lerp(tr->rotation.z, roll, t);

        }
    }

public:
    /// @brief パラメータ編集 UI と、上下動の周期・減衰比などの挙動の見立てを表示する
    void OnImGui() override {
#if RC_ENABLE_IMGUI
        // 調整値の表を見出しごとに区切って並べる（表の並びと kIntersectFieldEnd などの区切りは対）
        const auto fields = TuningFields_();
        const std::span<const TuningTable::Field> allFields(fields);

        ImGui::TextUnformatted("C-01: 交差判定");
        TuningTable::Draw(allFields.subspan(0, kIntersectFieldEnd), nullptr);
        ImGui::Checkbox("Use 4 Samples", &useFourSamples_);

        ImGui::Separator();
        ImGui::TextUnformatted("C-02: 浮力");
        TuningTable::Draw(allFields.subspan(kIntersectFieldEnd, kBuoyancyFieldEnd - kIntersectFieldEnd), nullptr);

        ImGui::Separator();
        ImGui::TextUnformatted("浸水（T-15: 撃沈時）");
        TuningTable::Draw(allFields.subspan(kBuoyancyFieldEnd, kFloodFieldEnd - kBuoyancyFieldEnd), nullptr);
        ImGui::Text("Flood Progress: %.2f  (effective density %.2f)",
                    floodProgress_, effectiveDensity_);
        if (Chaso::Entity* self = GetEntity()) {
            bool flooding = self->GetTagInt("flooding", 0) != 0;
            if (ImGui::Checkbox("Flooding", &flooding)) {
                if (flooding) self->SetTag("flooding", 1);
                else          self->ClearTag("flooding");
            }
        }

        // --- 挙動の見立て（ここを見ながら数値を合わせるのが早い） -------------
        // 平衡点まわりを線形化すると単振動になる。
        //   加速度 = (g / densityRatio) * (沈み込み率) - g なので、
        //   平衡から δ ずれたときの復元加速度は (g / (densityRatio * 全高)) * δ。
        //   つまり ω² = g / (densityRatio * 全高)。
        {
            const float full = (std::max)(p_.halfHeight * 2.0f, kMinDenominator);
            const float dens = (std::max)(p_.densityRatio, kMinDenominator);
            const float omega = std::sqrt((std::max)(p_.gravity, 0.0f) / (dens * full));
            const float period = (omega > kMinOmega) ? (kTwoPi / omega) : 0.0f;
            // 減衰比：平衡点では 沈み込み率 == densityRatio なので k = linearDrag * densityRatio
            const float zeta = (omega > kMinOmega)
                ? ((std::max)(p_.linearDrag, 0.0f) * dens) / (2.0f * omega) : 0.0f;
            const char* feel =
                (zeta < kZetaBouncy) ? "ぷかぷか跳ね続ける" :
                (zeta < kZetaTarget) ? "2〜3回跳ねて収まる（狙い）" :
                (zeta < kZetaCritical) ? "ほとんど跳ねない" : "跳ねずにじわっと戻る";
            ImGui::Separator();
            ImGui::Text("上下動の周期   : %.2f s", period);
            ImGui::Text("減衰比         : %.2f  %s", zeta, feel);
            ImGui::Text("水没時の浮力   : %+.2f m/s^2 (重力比 %.2f)",
                        p_.gravity / dens - p_.gravity, (p_.gravity > 0.0f) ? (1.0f / dens - 1.0f) : 0.0f);
            ImGui::Text("平衡時の露出   : 水面上に %.0f %%", (1.0f - dens) * kPercent);
            ImGui::TextWrapped(
                "跳ね返りが遅いなら Density Ratio を下げるか物体を小さくする（周期が縮む）。"
                "着水で潜りすぎるなら Quadratic Drag を上げる。跳ねすぎるなら Linear Drag を上げる。");
        }

        ImGui::Separator();
        ImGui::Checkbox("Align To Surface", &alignToSurface_);
        TuningTable::Draw(allFields.subspan(kFloodFieldEnd), nullptr);
        ImGui::Checkbox("Debug Draw", &debugDraw_);

        ImGui::Separator();
        if (!hasWater_) {
            ImGui::TextUnformatted("[!] WaterComponent が見つかりません");
        }
        ImGui::Text("Water Height : %.3f", waterHeight_);
        ImGui::Text("Submergence  : %.1f %%", submergence_ * kPercent);
        ImGui::Text("Equilibrium  : %.1f %% (= Density Ratio)", p_.densityRatio * kPercent);
        if (auto* rb = GetComponent<Chaso::RigidbodyComponent>()) {
            ImGui::Text("Velocity Y   : %.3f (Rigidbody)", rb->velocity.y);
        } else {
            ImGui::Text("Velocity Y   : %.3f (self)", velocity_.y);
        }
#endif
    }

    /// @brief 水面のサンプル点・喫水線・底面をギズモで描く
    /// @note RC_ENABLE_IMGUI が無効なビルドでは何も描かない
    void OnDebugRender() override {
#if RC_ENABLE_IMGUI
        if (!debugDraw_ || !hasWater_) return;
        auto* tr = GetComponent<Chaso::TransformComponent>();
        if (!tr) return;

        const Chaso::Vector4 waterLineColor = kWaterLineColor;
        const Chaso::Vector4 bottomColor    = kBottomColor;

        // 水面のサンプル点（4点なら十字に描く）
        const float r = p_.sampleRadius;
        const float rs = (p_.sampleRadiusSide > 0.0f) ? p_.sampleRadiusSide : p_.sampleRadius;
        const float cy = std::cos(tr->rotation.y);
        const float sy = std::sin(tr->rotation.y);
        const Chaso::Vector3 pts[kSampleCount] = {
            { tr->position.x + sy * r,  0.0f, tr->position.z + cy * r },
            { tr->position.x - sy * r,  0.0f, tr->position.z - cy * r },
            { tr->position.x + cy * rs, 0.0f, tr->position.z - sy * rs },
            { tr->position.x - cy * rs, 0.0f, tr->position.z + sy * rs },
        };
        if (useFourSamples_ && r > 0.0f) {
            for (const auto& p : pts) {
                const Chaso::Vector3 s = { p.x, SampleWater(p.x, p.z), p.z };
                Chaso::DrawWireSphere3D(s, kSamplePointRadius, waterLineColor,
                                        kSamplePointSegments, kSamplePointSegments, true);
            }
            Chaso::DrawLine3D({ pts[0].x, SampleWater(pts[0].x, pts[0].z), pts[0].z },
                           { pts[1].x, SampleWater(pts[1].x, pts[1].z), pts[1].z },
                           waterLineColor, true);
            Chaso::DrawLine3D({ pts[2].x, SampleWater(pts[2].x, pts[2].z), pts[2].z },
                           { pts[3].x, SampleWater(pts[3].x, pts[3].z), pts[3].z },
                           waterLineColor, true);
        }

        // 喫水線（水面）と底面を線でつないで、沈み込み量を目で見えるようにする
        const Chaso::Vector3 waterPt = { tr->position.x, waterHeight_, tr->position.z };
        const Chaso::Vector3 bottomPt = { tr->position.x, tr->position.y - p_.halfHeight, tr->position.z };
        Chaso::DrawWireSphere3D(waterPt, kMarkerRadius, waterLineColor, kMarkerSegments, kMarkerSegments, true);
        Chaso::DrawWireSphere3D(bottomPt, kMarkerRadius, bottomColor, kMarkerSegments, kMarkerSegments, true);
        Chaso::DrawLine3D(waterPt, bottomPt, bottomColor, true);
#endif
    }
};

REGISTER_SCRIPT(BuoyancyScript)
