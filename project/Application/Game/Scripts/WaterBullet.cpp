#include "ECS/ScriptableEntity.h"
#include "ECS/ScriptRegistry.h"
#include "ECS/TransformComponent.h"
#include "ECS/ColliderComponent.h"
#include "ECS/NativeScriptComponent.h"
#include "ECS/PrimitiveMeshComponent.h"
#include "ECS/CameraComponent.h"
#include "RenderCommon.h"
#include "Render/Systems/RenderInteractiveWater.h"
#include "Scene.h"
#include "Common/EngineConfig.h"
#include "Game/Framework/PlayerActions.h"
#include "Game/Framework/TagCodec.h"
#include "Game/Framework/TuningTable.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#if RC_ENABLE_IMGUI
#include "imgui/imgui.h"
#endif

/// @brief 自機弾が水中を進むときの調整値（全自機弾で共通）
/// @details 弾は実行時にコードで作られシーン JSON に保存されないため、値はここの既定値で決める。
///          Debug / Development では弾エンティティの Inspector から実行中に調整できる（終了すると戻る）。
///          不変条件の無い設定値の束なので struct のままにしている。
struct UnderwaterBulletTuning {
    float drag = 2.5f;            ///< 水の抵抗（毎秒 velocity *= exp(-drag)）。大きいほど水中で早く止まる
    float gravityScale = 0.3f;    ///< 水中での重力の倍率（浮力のぶん弱める）
    float minSpeed = 6.0f;        ///< この速さを下回ったら泡になって消える
    float bubbleInterval = 0.04f; ///< 水中の軌跡に泡を出す間隔（秒）
    int burstBubbles = 10;        ///< 水中で消える・当たるときに弾ける泡の数
    float inkTrailInterval = 0.05f; ///< 墨の弾が水中で墨の煙の尾を出す間隔（秒）
};

namespace {

/// @brief 0 除算を避けるための分母（長さの 2 乗）の下限
constexpr float kEpsilon = 1e-6f;

/// @brief これより短いベクトルは正規化しない（向きが定まらない）
constexpr float kMinNormalizeLength = 0.01f;

// --- 泡の粒の見た目 ---
constexpr int kBubbleScaleVariants = 3;   ///< 泡の大きさを変える段階の数
constexpr float kBubbleScaleStep = 0.05f; ///< 泡の大きさを 1 段階ごとに大きくする量
constexpr Chaso::Vector4 kBubbleColor = {0.8f, 0.9f, 1.0f, 0.6f}; ///< 泡の色（薄い水色の半透明）

/// @brief 泡を出す（大きさは base〜base+0.1 で少しずつ変える）
/// @param pos 出す位置（ワールド座標）
/// @param count 個数
/// @param baseScale 最小の大きさ
void SpawnBubbleParticles(const Chaso::Vector3& pos, int count, float baseScale) {
    for (int i = 0; i < count; ++i) {
        Chaso::EffectParticleSpawn bubble;
        bubble.kind = Chaso::EffectParticleKind::Bubble;
        bubble.position = pos;
        bubble.scale = baseScale + (i % kBubbleScaleVariants) * kBubbleScaleStep;
        bubble.color = kBubbleColor;
        Chaso::SpawnEffectParticle(bubble);
    }
}

/// @brief 水面に波を加える
/// @param pos 波を立てる位置（ワールド座標。y は見ない）
/// @param radius 波の半径（UV 単位。0.01 = 1m）
/// @param strength 波の強さ
/// @details 以前は「ワールド -50〜50 = UV 0〜1」に自前で変換していたため、原点から 50m 以上
///          離れると波が立たなかった。ハイトマップはカメラに合わせて動くので、ワールド座標で渡す。
void AddSurfaceWave(const Chaso::Vector3& pos, float radius, float strength) {
    Chaso::AddWaveSourceAtWorld(pos.x, pos.z, radius, strength);
}

/// @brief これより高い所で消えた弾は、水面に波・しぶき・墨を出さない（m）
/// @details 以前は空中の鳥に当てても、真下の水面に波紋が立っていた。
constexpr float kSurfaceEffectMaxHeight = 1.0f;

/// @brief 自機の墨の色の RGB（青みのある黒）
constexpr Chaso::Vector3 kInkRgb = {0.03f, 0.028f, 0.042f};

/// @brief 自機の墨の色
/// @param alpha 不透明度
/// @return 墨の色
/// @details 墨（青みのある黒）。以前は紫寄りにしていたが、水面では紫の影、粒では青いガラス玉に見えて
///          墨に見えなかった。粒は不透明の通常描画（敵の墨玉と同じ）にして、黒さはこの色で出す。
///          RailShooterController の弾の色・水面の墨の色（Chaso::SetWaterInkColor の既定値）とそろえる。
Chaso::Vector4 InkColor(float alpha) { return {kInkRgb.x, kInkRgb.y, kInkRgb.z, alpha}; }

/// @brief カメラにどれだけ近いと墨の演出を絞るか（m）。kNearCameraFull 以上離れていれば絞らない
/// @details 目の前で敵に当てたとき、飛沫や煙が画面いっぱいに広がって敵も照準も見えなくなっていた。
constexpr float kNearCameraMin = 2.0f;
constexpr float kNearCameraFull = 8.0f;

/// @brief 墨の煙（InkCloud）はカメラからこれより近い所には出さない（m）
constexpr float kInkCloudMinCameraDistance = 4.0f;

/// @brief カメラからの距離に応じた、墨の演出の強さ
/// @param cameraDistance カメラからの距離（m）
/// @return 0（kNearCameraMin 以下。最小限だけ出す）〜 1（kNearCameraFull 以上。そのまま出す）
float NearCameraFactor(float cameraDistance) {
    return std::clamp((cameraDistance - kNearCameraMin) / (kNearCameraFull - kNearCameraMin), 0.0f, 1.0f);
}

/// @brief カメラとの近さ（NearCameraFactor）に応じて、墨の量・大きさを絞る倍率の範囲
struct NearCameraRange {
    float atNear; ///< 目の前（closeness 0）での倍率
    float span;   ///< closeness 1（十分離れている）までに増える分

    /// @brief 近さに応じた倍率
    /// @param closeness NearCameraFactor の値（0 で目の前）
    /// @return atNear + span * closeness
    constexpr float At(float closeness) const { return atNear + span * closeness; }
};
constexpr NearCameraRange kNearCount = {0.3f, 0.7f};     ///< 墨の飛沫の数（目の前では 3 割）
constexpr NearCameraRange kNearSize = {0.6f, 0.4f};      ///< 墨の飛沫の大きさ（目の前では 6 割）
constexpr NearCameraRange kNearCloudSize = {0.5f, 0.5f}; ///< 水中で消える墨の煙の大きさ（目の前では半分）

// --- 水しぶきの粒の見た目（大きさ・色を少しずつ変える） ---
constexpr float kDropletBaseScale = 0.15f; ///< 水しぶきのいちばん小さい粒の大きさ
constexpr int kDropletScaleVariants = 4;   ///< 大きさを変える段階の数
constexpr float kDropletScaleStep = 0.05f; ///< 大きさを 1 段階ごとに大きくする量
constexpr float kDropletRedBase = 0.3f;    ///< 色の赤の最小値
constexpr int kDropletRedVariants = 3;     ///< 赤を変える段階の数
constexpr float kDropletRedStep = 0.15f;   ///< 赤を 1 段階ごとに足す量
constexpr float kDropletGreenBase = 0.6f;  ///< 色の緑の最小値
constexpr int kDropletGreenVariants = 2;   ///< 緑を変える段階の数
constexpr float kDropletGreenStep = 0.2f;  ///< 緑を 1 段階ごとに足す量
constexpr float kDropletBlue = 1.0f;       ///< 色の青
constexpr float kDropletAlpha = 0.85f;     ///< 不透明度
constexpr float kDropletImpact = 1.0f;     ///< 勢い（初速に掛かる）

/// @brief 水しぶきの粒を出す（空中で弾けた水の弾。水面の波は立てない）
/// @param pos 出す位置（ワールド座標）
/// @param count 個数
void SpawnWaterDroplets(const Chaso::Vector3& pos, int count) {
    for (int i = 0; i < count; ++i) {
        Chaso::EffectParticleSpawn splash;
        splash.kind = Chaso::EffectParticleKind::Splash;
        splash.position = pos;
        splash.scale = kDropletBaseScale + (i % kDropletScaleVariants) * kDropletScaleStep;
        const float r = kDropletRedBase + (i % kDropletRedVariants) * kDropletRedStep;
        const float g = kDropletGreenBase + (i % kDropletGreenVariants) * kDropletGreenStep;
        splash.color = { r, g, kDropletBlue, kDropletAlpha };
        splash.impactFactor = kDropletImpact;
        Chaso::SpawnEffectParticle(splash);
    }
}

// --- 墨の飛沫の見た目 ---
constexpr float kInkDropMinHeight = -0.05f; ///< これより低い（水中）ときは墨の飛沫を出さない（m）
constexpr int kInkDropBigEvery = 5;         ///< この個数ごとに 1 粒を大粒にする
constexpr float kInkDropBigScale = 1.8f;    ///< 大粒の大きさ（baseScale に対する倍率）
constexpr int kInkDropScaleVariants = 3;    ///< 大粒以外の大きさを変える段階の数
constexpr float kInkDropScaleStep = 0.25f;  ///< 大粒以外の大きさを 1 段階ごとに足す倍率

/// @brief 墨の飛沫を出す（空中・水面だけ。水中では出さない）
/// @param pos 出す位置（ワールド座標）
/// @param count 個数（0 以下なら何もしない）
/// @param baseScale いちばん小さい粒の大きさ
/// @param impact 勢い（初速に掛かる）
/// @details 粒は不透明の墨（InkDrop）。水面に落ちると、落ちた所に小さな墨の点を残す（エンジン側で行う）ので、
///          水面の墨が 1 つの丸い染みではなく、飛び散った点々になる。
void SpawnInkDroplets(const Chaso::Vector3& pos, int count, float baseScale, float impact) {
    if (pos.y < kInkDropMinHeight) return;
    for (int i = 0; i < count; ++i) {
        Chaso::EffectParticleSpawn drop;
        drop.kind = Chaso::EffectParticleKind::InkDrop;
        drop.position = pos;
        // 大小を混ぜる（小さい粒が多いほど飛び散った感じが出る）
        drop.scale = baseScale * ((i % kInkDropBigEvery == 0)
                                      ? kInkDropBigScale
                                      : (1.0f + (i % kInkDropScaleVariants) * kInkDropScaleStep));
        drop.color = InkColor(1.0f);
        drop.impactFactor = impact;
        Chaso::SpawnEffectParticle(drop);
    }
}

// --- 墨の煙の出し方 ---
constexpr float kGoldenAngle = 2.399963f;          ///< 黄金角（rad）。複数の煙を重ならないように散らす
constexpr float kInkCloudSpread = 0.8f;            ///< 2 個目以降をずらす距離（baseScale に対する倍率）
constexpr float kInkCloudVerticalRatio = 0.5f;     ///< 縦のずらし（ずらす距離に対する倍率。交互に上下へ）
constexpr float kInkCloudMaxUnderwaterY = -0.15f;  ///< 水中で出した煙の高さの上限（m。水面の上へ出さない）
constexpr int kInkCloudShrinkVariants = 3;         ///< 大きさを変える段階の数
constexpr float kInkCloudShrinkStep = 0.15f;       ///< 大きさを 1 段階ごとに小さくする割合

/// @brief 墨の煙を出す（水中で墨が広がる。空中でも使える）
/// @param pos 出す位置（ワールド座標）
/// @param count 個数（同じ場所に重ならないよう少しずつずらす）
/// @param baseScale 出現時の大きさ
/// @param alpha 出現時の不透明度
/// @param grow 膨らむ倍率（EffectParticleSpawn::impactFactor）
void SpawnInkClouds(const Chaso::Vector3& pos, int count, float baseScale, float alpha, float grow) {
    for (int i = 0; i < count; ++i) {
        const float a = static_cast<float>(i) * kGoldenAngle; // 黄金角で散らす
        const float r = (i == 0) ? 0.0f : baseScale * kInkCloudSpread;
        Chaso::EffectParticleSpawn cloud;
        cloud.kind = Chaso::EffectParticleKind::InkCloud;
        cloud.position = { pos.x + std::cos(a) * r,
                           pos.y + ((i % 2) ? kInkCloudVerticalRatio : -kInkCloudVerticalRatio) * r,
                           pos.z + std::sin(a) * r };
        // 水中で出した煙が、ずらした拍子に水面の上へ出ないようにする
        if (pos.y < 0.0f) cloud.position.y = (std::min)(cloud.position.y, kInkCloudMaxUnderwaterY);
        cloud.scale = baseScale * (1.0f - kInkCloudShrinkStep * static_cast<float>(i % kInkCloudShrinkVariants));
        cloud.color = InkColor(alpha);
        cloud.impactFactor = grow;
        Chaso::SpawnEffectParticle(cloud);
    }
}

/// @brief 墨の弾が発射直後、見た目の大きさを小さい所から広げる時間（秒）
/// @details 弾はカメラの位置から出るので、最初の数フレームは画面の真ん中を大きな玉が塞いでいた。
constexpr float kInkGrowTime = 0.12f;
constexpr float kInkGrowStartScale = 0.2f; ///< 発射直後の見た目の大きさ（元の大きさに対する倍率）
constexpr float kInkGrowScaleRange = 0.8f; ///< kInkGrowTime かけて広げる分（kInkGrowStartScale に足して 1 になる）

/// @brief 水面に墨を落とす（波紋テクスチャの墨チャンネル。その場で滲みながら薄れていく）
/// @param pos 落とす位置（ワールド座標。y は見ない）
/// @param radius 半径（UV 単位。0.01 = 1m）
/// @param amount 濃さ（1 で中心がほぼ墨色になる）
void DropInkOnWater(const Chaso::Vector3& pos, float radius, float amount) {
    Chaso::AddInkSourceAtWorld(pos.x, pos.z, radius, amount);
}

// ----------------------------------------------------------------------------
// 弾種（bullet_type タグ）ごとの振る舞い
// ----------------------------------------------------------------------------

/// @brief dir_x/y/z タグが無いときに GetTagInt が返す値（未指定の印）
constexpr int kMissingTag = -9999;

/// @brief 弾種ごとの、水面を打ったときの演出の値
/// @details 通常弾の値には呼び出し側で InkScale（拡散弾は 0.75 倍）を掛ける。重い弾はそのまま使う。
struct SurfaceFx {
    float waveRadius;    ///< 水面の波の半径（UV 単位。0.01 = 1m）
    float waveStrength;  ///< 水面の波の強さ
    float inkDropCount;  ///< 墨の飛沫の数（目の前で絞る前）
    float inkDropScale;  ///< 墨の飛沫のいちばん小さい粒の大きさ（目の前で絞る前）
    float inkDropImpact; ///< 墨の飛沫の勢い（初速に掛かる）
    float inkRadius;     ///< 水面に落とす墨の半径（UV 単位。0.01 = 1m）
    float inkAmount;     ///< 水面に落とす墨の濃さ（1 で中心がほぼ墨色）
};

/// @brief 通常弾・拡散弾：小さな波と少なめの墨
constexpr SurfaceFx kNormalSurfaceFx = {
    .waveRadius = 0.05f, .waveStrength = 0.5f,
    .inkDropCount = 8.0f, .inkDropScale = 0.06f, .inkDropImpact = 0.8f,
    .inkRadius = 0.008f, .inkAmount = 1.2f};

/// @brief 重い弾：大きく強い波と、大きく濃い墨
constexpr SurfaceFx kHeavySurfaceFx = {
    .waveRadius = 0.1f, .waveStrength = 1.5f,
    .inkDropCount = 12.0f, .inkDropScale = 0.09f, .inkDropImpact = 1.3f,
    .inkRadius = 0.015f, .inkAmount = 1.5f};

/// @brief 弾種（bullet_type タグ 0:通常 / 1:拡散 / 2:重い弾）ごとの違いをまとめた基底クラス
/// @details 以前は bulletType を文字列で持ち、ダメージ・重力・飛ばし方・着弾エフェクトの各所で
///          `if (bulletType == "heavy")` のように分岐していた。弾種を足すと分岐を全部探して
///          直す必要があったため、ポリモーフィズムで「弾種 1 つ = クラス 1 つ」にまとめた。
///          弾は状態を持たない（ダメージ等の値は WaterBullet 側に書き込む）ので、
///          各弾種は共有の const インスタンスを使い回す（Flyweight 的な使い方）。
///          既定の実装は「通常弾」の振る舞い。派生は違うところだけを override する。
class BulletKind {
public:
    virtual ~BulletKind() = default;

    /// @brief 弾種ごとのダメージ・重力・既定速度を反映する
    /// @param damage [in,out] 与えるダメージ
    /// @param gravity [in,out] 重力加速度（負で下向き）
    /// @param baseSpeed [in,out] 初速。速度タグが無いときだけ弾種の既定値で上書きする
    /// @param hasSpeedTag bullet_speed タグで速度が指定されているか
    /// @details 通常弾は何も書き換えない（WaterBullet の初期値 damage 1・gravity -3 のまま）。
    ///          プールで再利用された弾は reused の処理で初期値へ戻してから呼ばれる（D-13）。
    virtual void ApplyStats(int& damage, float& gravity, float& baseSpeed, bool hasSpeedTag) const {
        (void)damage;
        (void)gravity;
        (void)baseSpeed;
        (void)hasSpeedTag;
    }

    /// @brief dir_x/y/z タグから初速を決める
    /// @param self 弾のエンティティ（タグの読み出し元）
    /// @param isPlayerBullet 自機の弾か
    /// @param baseSpeed 初速の大きさ
    /// @param outVelocity [out] 決めた初速（決められなかったときは書き換えない）
    /// @return 初速を決めたら true
    /// @details 通常弾・重い弾は dir_x/y/z（1000 倍の整数、-9999 は未指定）を正規化した向きへ飛ばす。
    virtual bool AimFromTags(const Chaso::Entity& self, bool isPlayerBullet, float baseSpeed, Chaso::Vector3& outVelocity) const {
        (void)isPlayerBullet;
        const int dirX = self.GetTagInt("dir_x", kMissingTag);
        const int dirY = self.GetTagInt("dir_y", kMissingTag);
        const int dirZ = self.GetTagInt("dir_z", kMissingTag);
        if (dirX == kMissingTag || dirY == kMissingTag || dirZ == kMissingTag) return false;

        float dx = TagCodec::FromMilli(dirX);
        float dy = TagCodec::FromMilli(dirY);
        float dz = TagCodec::FromMilli(dirZ);
        float len = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (len > kMinNormalizeLength) { dx /= len; dy /= len; dz /= len; }
        else { dx = 0.0f; dy = 0.0f; dz = 1.0f; }
        outVelocity = { dx * baseSpeed, dy * baseSpeed, dz * baseSpeed };
        return true;
    }

    /// @brief 水中で消えるときに弾ける泡の倍率
    /// @return s_underwater.burstBubbles に掛ける倍率
    virtual int BurstBubbleMultiplier() const { return 1; }

    /// @brief 水上で消えるときに添える泡の数
    /// @return 泡の数
    virtual int SurfaceBubbleCount() const { return kSurfaceBubbles; }

    /// @brief 水面の波と水しぶきを出す（泡は出さない）
    /// @param pos 出す位置（ワールド座標）
    /// @details 通常弾は小さな波と、大きさ・色を少しずつ変えた水しぶきを 12 粒散らす。
    ///          水しぶき・泡・水柱は Entity を作らず、エンジンのエフェクト粒として出す。
    ///          （以前は 1 粒ごとに Entity＋専用メッシュ＋スクリプトを作っており、
    ///            弾を撃つと数百個の Entity が増えて更新・描画・エディタ表示が重くなっていた）
    virtual void SpawnSurfaceEffect(const Chaso::Vector3& pos) const {
        AddSurfaceWave(pos, kNormalSurfaceFx.waveRadius, kNormalSurfaceFx.waveStrength);
        SpawnWaterDroplets(pos, kSurfaceDroplets);
    }

    /// @brief 墨の量・大きさの倍率（弾の見た目の大きさに合わせる）
    /// @return 倍率（通常弾 1）
    virtual float InkScale() const { return kInkScale; }

    /// @brief 墨の弾（自機の弾）が水面を打ったときの演出
    /// @param pos 水面の位置（ワールド座標）
    /// @param closeness カメラからの距離に応じた強さ（NearCameraFactor。0 で目の前）。※ near は Windows のマクロなので変数名に使わない
    /// @details 小さな波と墨の飛沫に加え、水面に墨を落とす。落とした墨はその場で滲みながら薄れていく
    ///          （Chaso::AddInkSourceAtWorld。水面シェーダーが墨色に塗る）。目の前では飛沫を減らし小さくする。
    virtual void SpawnInkSurfaceEffect(const Chaso::Vector3& pos, float closeness) const {
        const float s = InkScale();
        AddSurfaceWave(pos, kNormalSurfaceFx.waveRadius * s, kNormalSurfaceFx.waveStrength * s);
        SpawnInkDroplets(pos, static_cast<int>(std::lround(kNormalSurfaceFx.inkDropCount * s * kNearCount.At(closeness))),
                         kNormalSurfaceFx.inkDropScale * s * kNearSize.At(closeness), kNormalSurfaceFx.inkDropImpact);
        DropInkOnWater(pos, kNormalSurfaceFx.inkRadius * s, kNormalSurfaceFx.inkAmount);
    }

protected:
    /// @brief 基底だけを直接作らせない（必ず派生の弾種を使う）
    BulletKind() = default;

private:
    static constexpr int kSurfaceDroplets = 12; ///< 通常弾が水面を打ったときの水しぶきの粒の数
    static constexpr int kSurfaceBubbles = 4;   ///< 通常弾が水上で消えるときに添える泡の数
    static constexpr float kInkScale = 1.0f;    ///< 通常弾の墨の量・大きさの倍率
};

/// @brief 通常弾（bullet_type = 0）。基底の既定の振る舞いそのもの
class NormalBulletKind final : public BulletKind {};

/// @brief 拡散弾（bullet_type = 1）。少し軽く、水平方向へ山なりに飛ぶ
class SpreadBulletKind final : public BulletKind {
public:
    /// @brief ダメージ 1・重力 -2.5、速度タグが無ければ初速 35
    void ApplyStats(int& damage, float& gravity, float& baseSpeed, bool hasSpeedTag) const override {
        damage = kDamage;
        gravity = kGravity;
        if (!hasSpeedTag) baseSpeed = kDefaultSpeed;
    }

    /// @brief 自機の拡散弾はレティクルの向き（dir_x/y/z）へ飛ばし、山なりにするため上向き 1.5 を足す
    /// @details 以前は向きの水平成分だけを使い縦の初速を 1.5 に固定していたため、
    ///          照準を上下に動かしても拡散弾は常に同じ高さへ飛んでいた。
    ///          敵弾の拡散は向きを決めない（以前の実装どおり。ShipEnemyScript の D-13 参照）。
    bool AimFromTags(const Chaso::Entity& self, bool isPlayerBullet, float baseSpeed, Chaso::Vector3& outVelocity) const override {
        if (!isPlayerBullet) return false;
        if (!BulletKind::AimFromTags(self, isPlayerBullet, baseSpeed, outVelocity)) return false;
        outVelocity.y += kAimLift;
        return true;
    }

    /// @brief 拡散弾は弾が小さい（0.2）ので墨も少なめ
    float InkScale() const override { return kInkScale; }

private:
    static constexpr float kInkScale = 0.75f;    ///< 墨の量・大きさの倍率（弾が小さいので少なめ）
    static constexpr int kDamage = 1;            ///< ダメージ
    static constexpr float kGravity = -2.5f;     ///< 重力加速度（通常弾より少し軽い）
    static constexpr float kDefaultSpeed = 35.0f; ///< 速度タグが無いときの初速
    static constexpr float kAimLift = 1.5f;      ///< 山なりにするため自機の拡散弾の初速に足す上向きの速さ
};

/// @brief 重い弾（bullet_type = 2）。高ダメージで遅く、速く落ち、着弾で水柱が立つ
class HeavyBulletKind final : public BulletKind {
public:
    /// @brief ダメージ 3・重力 -6（重いので速く落ちる）、速度タグが無ければ初速 25（重いので遅い）
    void ApplyStats(int& damage, float& gravity, float& baseSpeed, bool hasSpeedTag) const override {
        damage = kDamage;
        gravity = kGravity;
        if (!hasSpeedTag) baseSpeed = kDefaultSpeed;
    }

    /// @brief 水中で消えるときは泡を 2 倍出す
    int BurstBubbleMultiplier() const override { return kBurstBubbleMultiplier; }

    /// @brief 水上で消えるときは泡を 8 個添える
    int SurfaceBubbleCount() const override { return kSurfaceBubbles; }

    /// @brief 大きく強い波と、水柱を 1 本出す（水しぶきの粒は出さない）
    void SpawnSurfaceEffect(const Chaso::Vector3& pos) const override {
        AddSurfaceWave(pos, kHeavySurfaceFx.waveRadius, kHeavySurfaceFx.waveStrength);
        SpawnColumn(pos);
    }

    /// @brief 重い弾は弾が大きい（0.6）ので墨も多め
    float InkScale() const override { return kInkScale; }

    /// @brief 墨の弾でも水柱は立てる（水を押し上げる勢いは同じ）。墨は大きく濃く落とす
    /// @details 目の前（closeness が小さい）では高さ 15m 以上の水柱で前が見えなくなるので立てない
    void SpawnInkSurfaceEffect(const Chaso::Vector3& pos, float closeness) const override {
        AddSurfaceWave(pos, kHeavySurfaceFx.waveRadius, kHeavySurfaceFx.waveStrength);
        if (closeness > kColumnMinCloseness) SpawnColumn(pos);
        SpawnInkDroplets(pos, static_cast<int>(std::lround(kHeavySurfaceFx.inkDropCount * kNearCount.At(closeness))),
                         kHeavySurfaceFx.inkDropScale * kNearSize.At(closeness), kHeavySurfaceFx.inkDropImpact);
        DropInkOnWater(pos, kHeavySurfaceFx.inkRadius, kHeavySurfaceFx.inkAmount);
    }

private:
    static constexpr int kDamage = 3;             ///< ダメージ
    static constexpr float kGravity = -6.0f;      ///< 重力加速度（重いので速く落ちる）
    static constexpr float kDefaultSpeed = 25.0f; ///< 速度タグが無いときの初速（重いので遅い）
    static constexpr int kBurstBubbleMultiplier = 2; ///< 水中で消えるときに弾ける泡の倍率
    static constexpr int kSurfaceBubbles = 8;     ///< 水上で消えるときに添える泡の数
    static constexpr float kInkScale = 1.6f;      ///< 墨の量・大きさの倍率（弾が大きいので多め）
    static constexpr float kColumnMinCloseness = 0.25f; ///< 墨の弾はカメラとの近さがこれ以下なら水柱を立てない
    static constexpr float kColumnScale = 1.5f;   ///< 水柱の出始めの太さ
    static constexpr Chaso::Vector4 kColumnColor = {0.9f, 0.95f, 1.0f, 1.0f}; ///< 水柱の色（白に近い水色）
    static constexpr float kColumnImpact = 1.5f;  ///< 水柱の伸びる勢い（旧 HeavySplash の impact_factor = 150）

    /// @brief 水柱：太さ 1.5 の平たい状態から一気に伸びる（旧 HeavySplash の impact_factor = 150）
    /// @param pos 水柱の根元（ワールド座標）
    static void SpawnColumn(const Chaso::Vector3& pos) {
        Chaso::EffectParticleSpawn column;
        column.kind = Chaso::EffectParticleKind::HeavySplash;
        column.position = pos;
        column.scale = kColumnScale;
        column.color = kColumnColor;
        column.impactFactor = kColumnImpact;
        Chaso::SpawnEffectParticle(column);
    }
};

/// @brief 通常弾の共有インスタンス
/// @return 通常弾
const BulletKind& NormalKind() {
    static const NormalBulletKind kKind{};
    return kKind;
}

/// @brief 拡散弾の共有インスタンス
/// @return 拡散弾
const BulletKind& SpreadKind() {
    static const SpreadBulletKind kKind{};
    return kKind;
}

/// @brief 重い弾の共有インスタンス
/// @return 重い弾
const BulletKind& HeavyKind() {
    static const HeavyBulletKind kKind{};
    return kKind;
}

/// @brief bullet_type タグの値から弾種を引く（Factory Method）
/// @param tag bullet_type タグの値（0:normal / 1:spread / 2:heavy）
/// @return 弾種。未知の値なら nullptr（呼び出し側は今の弾種のまま。再利用時は通常弾に戻してあるので通常弾になる）
/// @details タグ（int）→ 振る舞いクラスへの変換をここ 1 か所に閉じ込め、
///          WaterBullet 本体からは弾種の番号を見えなくするために置いた。
const BulletKind* FindBulletKind(int tag) {
    if (tag == 0) return &NormalKind();
    if (tag == 1) return &SpreadKind();
    if (tag == 2) return &HeavyKind();
    return nullptr;
}

// ----------------------------------------------------------------------------
// 撃ち手の陣営（自機の弾 / 敵の弾）ごとの振る舞い
// ----------------------------------------------------------------------------

/// @brief 弾の撃ち手の陣営（自機 / 敵）ごとの違いをまとめた基底クラス
/// @details 以前は `isPlayerBullet` の bool で、当たる相手・水面での扱い・撃ち落とし・スコア加算を
///          あちこちで if 分岐していた。陣営ごとの規則を 1 クラスにまとめ、ポリモーフィズムで呼ぶ。
///          陣営はエンティティ名（"PlayerBullet" かどうか）で決まる。
class BulletFaction {
public:
    virtual ~BulletFaction() = default;

    /// @brief 命中したらダメージを与える相手か
    /// @param other 調べる相手
    /// @return ダメージ対象なら true
    virtual bool IsDamageTarget(const Chaso::Entity& other) const = 0;

    /// @brief 宝箱などのアイテム（is_item）にも当たるか
    /// @return 当たるなら true
    virtual bool HitsItems() const = 0;

    /// @brief 水面（y = 0）を越えて進めるか
    /// @return 進めるなら true（false なら着水で消える）
    virtual bool PassesWaterSurface() const = 0;

    /// @brief 自機の弾で撃ち落とされる弾か
    /// @param self 弾自身のエンティティ（"shootable" タグを見る）
    /// @return 撃ち落とされるなら true
    virtual bool IsShootable(const Chaso::Entity& self) const = 0;

    /// @brief ダメージ対象に当てたらスコアを加算するか
    /// @return 加算するなら true
    virtual bool ScoresOnHit() const = 0;

    /// @brief 墨の弾か（着弾・水面・水中の演出を墨で出すか）
    /// @return 墨なら true（false なら水の弾として水しぶき・泡を出す）
    virtual bool IsInk() const = 0;

    /// @brief 当たり判定の対象か（ダメージ対象・地形・アイテム）
    /// @param other 調べる相手
    /// @return 対象なら true
    bool IsCollisionTarget(const Chaso::Entity& other) const {
        const bool isTerrainEntity = (other.GetTagInt("is_terrain", 0) == 1);
        return IsDamageTarget(other) || isTerrainEntity || (HitsItems() && other.GetTagInt("is_item", 0) == 1);
    }

protected:
    /// @brief 基底だけを直接作らせない
    BulletFaction() = default;
};

/// @brief 自機の弾（"PlayerBullet"）
class PlayerBulletFaction final : public BulletFaction {
public:
    /// @brief 敵（is_enemy）に当たる
    bool IsDamageTarget(const Chaso::Entity& other) const override { return other.GetTagInt("is_enemy", 0) == 1; }
    /// @brief 宝箱などのアイテムにも当たる（ポイント加算はアイテム側が行う）
    bool HitsItems() const override { return true; }
    /// @brief 水面を越えてしぶきを上げ、そのまま進む
    bool PassesWaterSurface() const override { return true; }
    /// @brief 自機の弾は撃ち落とされない
    bool IsShootable(const Chaso::Entity& self) const override {
        (void)self;
        return false;
    }
    /// @brief 敵に当てたらスコア +1
    bool ScoresOnHit() const override { return true; }
    /// @brief 自機（タコ）の弾は墨（T-24）
    bool IsInk() const override { return true; }
};

/// @brief 敵の弾（"EnemyBullet" など、PlayerBullet 以外）
class EnemyBulletFaction final : public BulletFaction {
public:
    /// @brief プレイヤー（is_player）に当たる
    bool IsDamageTarget(const Chaso::Entity& other) const override { return other.GetTagInt("is_player", 0) == 1; }
    /// @brief アイテムには当たらない
    bool HitsItems() const override { return false; }
    /// @brief 着水で消える（砲弾が水面で弾ける演出を残す）
    bool PassesWaterSurface() const override { return false; }
    /// @brief `shootable` の付いた敵弾（船の砲弾）は撃ち落とせる
    bool IsShootable(const Chaso::Entity& self) const override { return self.GetTagInt("shootable", 0) == 1; }
    /// @brief 敵弾が当たってもスコアは増えない
    bool ScoresOnHit() const override { return false; }
    /// @brief 敵の弾（船の砲弾など）は水の弾のまま
    bool IsInk() const override { return false; }
};

/// @brief 弾の陣営を名前から決める
/// @param self 弾のエンティティ（nullptr なら敵の弾として扱う。以前の実装と同じ）
/// @return 陣営の共有インスタンス
const BulletFaction& FactionOf(const Chaso::Entity* self) {
    static const PlayerBulletFaction kPlayer{};
    static const EnemyBulletFaction kEnemy{};
    if (self && self->GetName() == "PlayerBullet") return kPlayer;
    return kEnemy;
}

} // namespace

/// @brief 水弾の飛行・命中判定・着弾演出を行うスクリプト
/// @details タグ（bullet_type / bullet_speed / dir_* 等）から初期速度を決め、重力付きで飛ばす。
///          移動線分のレイキャストで命中を判定し、消滅時はエンティティを破棄せず非アクティブ化してプールに戻す。
///          自機弾は水面を越えても消えず、しぶきを出して水中（または水上）へ進む。空中から飛び込んだ弾は
///          抵抗で減速し、泡の軌跡を残して、遅くなったら泡になって消える（水中で撃った弾は減速しない）。
///          敵弾は従来どおり水面で消える。
///          自機の弾はタコの墨（T-24）で、着弾・着水・水中の演出を墨で出す（BulletFaction::IsInk）。
///          水面を打つと水面に墨が落ち、その場で滲みながら薄れていく（Chaso::AddInkSourceAtWorld）。
///          敵の弾は水の弾のまま。
///          弾種ごとの違いは BulletKind、撃ち手の陣営ごとの違いは BulletFaction に分けている。
///
///          生存中 / 消滅済み・空中 / 水中は bool フラグのままにしている（State パターンにしない）。
///          消滅は Die() で非アクティブ化した瞬間にプールへ戻り、次の再利用で reused タグから
///          全部リセットされるだけの一時的な状態で、遷移も「飛行 → 消滅」の一方向しかない。
///          空中 / 水中も物理の係数が変わるだけなので、状態クラスに分けると却って追いにくくなるため。
class WaterBullet : public Chaso::ScriptableEntity {
protected:
    /// @brief 弾が消えた理由（消えるときの演出を変える）
    enum class DeathCause {
        Fade,     ///< 寿命切れ・水中で止まった（外れ）
        Terrain,  ///< 地形に当たった（外れ）
        Target,   ///< ダメージ対象（敵 / 自機）に当たった
        Item,     ///< 宝箱などのアイテムに当たった
        ShotDown, ///< 自機の弾に撃ち落とされた（敵弾）
    };

    /// @brief 弾を消滅させる（現在位置に演出を出して非アクティブ化）
    /// @param cause 消えた理由（命中か外れかで演出を変える）
    /// @note 二重に呼ばれても 1 回だけ処理する
    void Die(DeathCause cause) {
        if (isDead_) return;
        isDead_ = true;
        if (Chaso::Entity* self = GetEntity()) {
            if (auto* tr = self->GetComponent<Chaso::TransformComponent>()) {
                SpawnSplash(tr->position, cause);
            }
            // エンティティを破棄せず、非アクティブにしてプール（再利用）する
            self->SetActive(false);
            initialized_ = false;
        }
    }

    /// @brief 経過時間を初期化し、未付与なら球のトリガーコライダーを付ける
    void OnCreate() override {
        elapsed_ = 0.0f;
        // ColliderComponent が無ければ半径 1 の球コライダーを付与する
        Chaso::Entity* self = GetEntity();
        if (self && !self->HasComponent<Chaso::ColliderComponent>()) {
            auto* col = &self->AddComponent<Chaso::ColliderComponent>();
            col->shape = Chaso::ColliderComponent::Shape::Sphere;
            col->radius = kColliderRadius;
            col->isTrigger = true; // 物理反射させずイベントだけ取る
        }
    }

    /// @brief 初回に速度を決定し、重力付きで移動・命中判定・撃ち落とし判定・寿命／着水判定を行う
    /// @param deltaTime 前フレームからの経過時間（秒）
    void OnUpdate(float deltaTime) override {
        Chaso::Entity* self = GetEntity();
        // プールから再利用された弾（reused タグ付き）は状態をリセットして撃ち直しに備える
        if (self && self->GetTagInt("reused", 0) == 1) {
            elapsed_ = 0.0f;
            markedForDestroy_ = false;
            isDead_ = false;
            initialized_ = false;
            velocity_ = {0.0f, 0.0f, 0.0f};
            inWater_ = false;
            bubbleTimer_ = 0.0f;
            trailTimer_ = 0.0f;
            // D-13: 弾種で書き換わる値も初期値へ戻す。以前は戻しておらず、重い弾を一度プールへ入れると
            // そのスロットは以後ずっと damage 3・gravity -6 のまま（通常弾として撃っても）だった
            damage_ = kDefaultDamage;
            gravity_ = kDefaultGravity;
            lifetime_ = kDefaultLifetime;
            kind_ = &NormalKind();
            homingTarget_ = 0;
            homingCache_.reset();
            self->ClearTag("reused");
        }

        if (markedForDestroy_ || isDead_) return;

        auto* tr = GetComponent<Chaso::TransformComponent>();
        if (!tr) return;

        Chaso::Scene* scene = GetScene();
        if (!scene) return;

        // 初回更新時に、エンティティ名とタグから弾種・速度・寿命・飛行方向を決める
        if (!initialized_) {
            if (self) {
                InitializeFromTags(*self, tr->position);
            }
            // 水中から撃った弾（自機が潜っているとき）は従来どおり減速させない。
            // 減速するのは「空中から水に飛び込んだ」弾だけ（水中戦の射程を変えないため）
            inWater_ = false;
            bubbleTimer_ = 0.0f;
            baseScale_ = tr->scale; // 撃ち手が決めた見た目の大きさ（墨の弾はここまで広げる）
            initialized_ = true;
        }

        const BulletFaction& faction = FactionOf(self);

        // 敵弾は自機の大墨に飲まれたら消える（撃ち落とされたときと同じ消え方）
        if (self && self->GetName() == "EnemyBullet" && PlayerActions::BombSerial() != bombSerial_) {
            Die(DeathCause::ShotDown);
            return;
        }

        // 自機の追尾弾（八腕ロックオン・弾き返し）は狙った敵へ向きを曲げる
        if (homingTarget_ != 0) SteerTowardTarget(scene, deltaTime);

        // 墨の弾は発射直後だけ小さく出し、kInkGrowTime かけて元の大きさへ広げる。
        // 弾はカメラの位置から出るので、最初から元の大きさだと画面の真ん中を黒い玉が塞ぐ
        if (faction.IsInk()) {
            const float g = (std::min)(1.0f, kInkGrowStartScale + kInkGrowScaleRange * (elapsed_ / kInkGrowTime));
            tr->scale = {baseScale_.x * g, baseScale_.y * g, baseScale_.z * g};
        }

        // === 物理（重力を加えて移動。水中では抵抗で減速し、重力も弱まる） ===
        Chaso::Vector3 oldPos = tr->position;
        if (inWater_ && homingTarget_ == 0) { // 追尾弾は水中でも減速させない（潜った敵まで届かせる）
            const float k = std::exp(-s_underwater.drag * deltaTime);
            velocity_.x *= k;
            velocity_.y *= k;
            velocity_.z *= k;
            velocity_.y += gravity_ * s_underwater.gravityScale * deltaTime;
        } else {
            velocity_.y += gravity_ * deltaTime;
        }
        tr->position.x += velocity_.x * deltaTime;
        tr->position.y += velocity_.y * deltaTime;
        tr->position.z += velocity_.z * deltaTime;

        // 連続衝突判定（CCD）：高速な弾のすり抜けを防ぐため、前フレーム位置→現在位置のレイで最も手前の命中を探す
        Chaso::Vector3 diff = { tr->position.x - oldPos.x, tr->position.y - oldPos.y, tr->position.z - oldPos.z };
        float distSq = diff.x * diff.x + diff.y * diff.y + diff.z * diff.z;
        if (distSq > kMinMoveSq) {
            float dist = std::sqrt(distSq);
            Chaso::Ray ray;
            ray.origin = oldPos;
            ray.direction = { diff.x / dist, diff.y / dist, diff.z / dist };

            float closestDist = dist;
            Chaso::Entity* hitEntity = nullptr;
            Chaso::Vector3 hitPoint = tr->position;

            // 候補は BVH から引く（以前は弾 1 発ごとに全エンティティを走査しており、
            // 弾 20 発で毎フレーム数 ms かかっていた）。範囲は今回の移動線分を、
            // 自分の半径と余裕（同じフレームで相手が少し動いた分）だけ広げた箱。
            float myRadius = 0.0f;
            if (auto* myCol = GetComponent<Chaso::ColliderComponent>()) {
                myRadius = myCol->radius * (std::max)((std::max)(std::abs(tr->scale.x), std::abs(tr->scale.y)), std::abs(tr->scale.z));
            }
            const float pad = myRadius + kSweepMargin;
            const Chaso::BoundingBox sweepBox = {
                {(std::min)(oldPos.x, tr->position.x) - pad, (std::min)(oldPos.y, tr->position.y) - pad,
                 (std::min)(oldPos.z, tr->position.z) - pad},
                {(std::max)(oldPos.x, tr->position.x) + pad, (std::max)(oldPos.y, tr->position.y) + pad,
                 (std::max)(oldPos.z, tr->position.z) + pad}};
            static std::vector<Chaso::Entity*> s_candidates; // 使い回して毎フレームの確保をなくす
            s_candidates.clear();
            scene->QueryColliderCandidates(sweepBox, [](Chaso::Entity* c) { s_candidates.push_back(c); });

            for (Chaso::Entity* e : s_candidates) {
                if (e == self || !e->IsActive() || e->IsPendingDestroy()) continue;

                const std::string& eName = e->GetName();
                // 弾やパーティクルなど、確実に当たり判定対象外のものはGetComponentやGetTagの前に除外する（超高速化）
                if (eName == "Splash" || eName == "Bubble" || eName == "HeavySplash" ||
                    eName == "PlayerBullet" || eName == "EnemyBullet" || eName == "Wake" ||
                    eName == "Effects" || eName == "PlayerBullets" || eName == "EnemyBullets") {
                    continue;
                }

                auto* eCol = e->GetComponent<Chaso::ColliderComponent>();
                auto* eTr = e->GetComponent<Chaso::TransformComponent>();
                if (!eCol || !eCol->IsEnabled() || !eTr) continue;

                // 疎結合: タグで当たり判定対象かチェック（対象は陣営ごとに違う）
                if (!faction.IsCollisionTarget(*e)) continue;

                // 相手コライダーを自分の半径ぶん膨らませ、レイ（点）との交差判定に置き換える
                Chaso::Vector3 scaledCenter = {
                    eCol->center.x * eTr->scale.x,
                    eCol->center.y * eTr->scale.y,
                    eCol->center.z * eTr->scale.z
                };
                Chaso::Vector3 center = Chaso::Add(eTr->position, scaledCenter);

                float t = -1.0f;
                bool hit = false;
                if (eCol->shape == Chaso::ColliderComponent::Shape::Sphere) {
                    float r = eCol->radius * (std::max)((std::max)(std::abs(eTr->scale.x), std::abs(eTr->scale.y)), std::abs(eTr->scale.z));
                    auto* myCol = GetComponent<Chaso::ColliderComponent>();
                    if (myCol) {
                        float myR = myCol->radius * (std::max)((std::max)(std::abs(tr->scale.x), std::abs(tr->scale.y)), std::abs(tr->scale.z));
                        r += myR;
                    }
                    hit = Chaso::IntersectRaySphere(ray, center, r, t);
                } else if (eCol->shape == Chaso::ColliderComponent::Shape::AABB) {
                    Chaso::Vector3 h = { std::abs(eCol->size.x * eTr->scale.x * 0.5f), std::abs(eCol->size.y * eTr->scale.y * 0.5f), std::abs(eCol->size.z * eTr->scale.z * 0.5f) };
                    auto* myCol = GetComponent<Chaso::ColliderComponent>();
                    if (myCol) {
                        float myR = myCol->radius * (std::max)((std::max)(std::abs(tr->scale.x), std::abs(tr->scale.y)), std::abs(tr->scale.z));
                        h.x += myR; h.y += myR; h.z += myR;
                    }
                    Chaso::Vector3 minBox = Chaso::Sub(center, h);
                    Chaso::Vector3 maxBox = Chaso::Add(center, h);
                    hit = Chaso::IntersectRayAABB(ray, minBox, maxBox, t);
                }

                // 移動距離内で最も近い命中を採用する
                if (hit && t >= 0.0f && t <= closestDist) {
                    closestDist = t;
                    hitEntity = e;
                    hitPoint = Chaso::Add(ray.origin, Chaso::Mul(ray.direction, t));
                }
            }

            // 命中点へ位置を戻してから衝突処理を行う
            if (hitEntity) {
                // 水面を越えたのと同じフレームで当たった場合も、先に水面のしぶきを出す
                if (faction.PassesWaterSurface() && ((oldPos.y > 0.0f) != (hitPoint.y > 0.0f))) {
                    const float denom = oldPos.y - hitPoint.y;
                    const float t = (std::abs(denom) > kEpsilon) ? (oldPos.y / denom) : 0.0f;
                    SpawnSurfaceSplash({oldPos.x + (hitPoint.x - oldPos.x) * t, 0.0f,
                                        oldPos.z + (hitPoint.z - oldPos.z) * t});
                }
                tr->position = hitPoint;
                OnCollision(hitEntity, hitPoint);
                if (isDead_) return;
            }
        }

        // 撃ち落とし：`shootable` の付いた敵弾（船の砲弾）は、自機の弾が近くを通ると両方消える
        if (faction.IsShootable(*self)) {
            if (TryShootDown(scene, self, oldPos, tr->position)) return;
        }

        // 寿命切れで消滅
        elapsed_ += deltaTime;
        if (elapsed_ >= lifetime_) {
            Die(DeathCause::Fade);
            return;
        }

        // 水面（y = 0）をどちら向きにでも跨いだとき
        const bool crossedDown = (oldPos.y > 0.0f && tr->position.y <= 0.0f);
        const bool crossedUp = (oldPos.y < 0.0f && tr->position.y >= 0.0f);
        if (crossedDown || crossedUp) {
            // 水面を越えた点
            const float denom = oldPos.y - tr->position.y;
            const float t = (std::abs(denom) > kEpsilon) ? (oldPos.y / denom) : 0.0f;
            const Chaso::Vector3 surfacePos = {
                oldPos.x + (tr->position.x - oldPos.x) * t,
                0.0f,
                oldPos.z + (tr->position.z - oldPos.z) * t};
            if (!faction.PassesWaterSurface()) {
                // 敵弾は従来どおり着水で消滅（砲弾が水面で弾ける演出を残す）。
                // 以前は水面より下（y < 0）の位置のまま消していたので、水中の扱いになって泡しか出ていなかった。
                // 水面の点へ戻してから消し、水面の波・しぶきを出す
                tr->position = surfacePos;
                Die(DeathCause::Fade);
                return;
            }
            // 自機弾は水面を越えた点でしぶきを上げ、そのまま進む
            SpawnSurfaceSplash(surfacePos);
            inWater_ = crossedDown;
            if (inWater_) SpawnBubbleParticles(surfacePos, kDiveBubbleCount, kDiveBubbleScale); // 潜り込んだ瞬間の泡
        }

        // 墨の弾は水中にいる間、墨の煙の尾を引く（水中で撃った弾も、飛び込んだ弾も）。
        // 水中で撃つと弾はカメラの位置から出るので、カメラのすぐ前では出さない（画面の真ん中が煙で塞がる）
        if (faction.IsInk() && tr->position.y < 0.0f) {
            trailTimer_ += deltaTime;
            if (trailTimer_ >= s_underwater.inkTrailInterval) {
                trailTimer_ = 0.0f;
                if (CameraDistance(tr->position) >= kInkCloudMinCameraDistance) {
                    SpawnInkClouds(tr->position, 1, kInkTrailCloudScale * kind_->InkScale(), kInkTrailCloudAlpha,
                                   kInkTrailCloudGrow);
                }
            }
        }

        // 飛び込んだ弾：軌跡を残し（水の弾は泡。墨の弾は上の墨の尾）、遅くなったら消える
        if (inWater_) {
            if (!faction.IsInk()) {
                bubbleTimer_ += deltaTime;
                if (bubbleTimer_ >= s_underwater.bubbleInterval) {
                    bubbleTimer_ = 0.0f;
                    SpawnBubbleParticles(tr->position, 1, kTrailBubbleScale);
                }
            }
            const float speedSq = velocity_.x * velocity_.x + velocity_.y * velocity_.y + velocity_.z * velocity_.z;
            if (speedSq < s_underwater.minSpeed * s_underwater.minSpeed) {
                Die(DeathCause::Fade);
                return;
            }
        }
    }

public:
    /// @brief 弾の調整値と、水中を進む自機弾の調整値を Inspector に出す（値は全弾で共通）
    void OnImGui() override {
#if RC_ENABLE_IMGUI
        TuningTable::Draw(UnderwaterFields_(), "Underwater (shared by all PlayerBullets)");
        ImGui::DragInt("Burst Bubbles##WaterBullet", &s_underwater.burstBubbles, 1.0f, 0, kBurstBubblesMax);
        ImGui::Text("InWater: %s", inWater_ ? "yes" : "no");
        TuningTable::Draw(TuningFields_(), "WaterBullet (shared by all bullets)");
#endif
    }

    /// @brief 調整値の表を JSON へ書き出す
    /// @return 書き出した json
    /// @details 弾は実行時にプールから作られ普段はシーンに保存されないが、保存されたときに値が残るようにしておく
    nlohmann::json Serialize() override {
        nlohmann::json j = Chaso::ScriptableEntity::Serialize();
        TuningTable::Save(j, TuningFields_());
        TuningTable::Save(j, UnderwaterFields_());
        return j;
    }

    /// @brief 調整値の表を JSON から読み込む（キーが無い値は今の値のまま）
    /// @param j 読み込み元
    void Deserialize(const nlohmann::json& j) override {
        Chaso::ScriptableEntity::Deserialize(j);
        TuningTable::Load(j, TuningFields_());
        TuningTable::Load(j, UnderwaterFields_());
    }

    /// @brief 命中相手の種類（アイテム／敵・プレイヤー／地形）に応じてダメージやスコアを積み、弾を消滅させる
    /// @param other 命中した相手エンティティ
    /// @param contactPoint 命中位置（ワールド座標、ログ出力に使用）
    /// @note ダメージは相手の "pending_damage" タグ、スコアはカメラの "score_add" タグに加算して通知する
    void OnCollision(Chaso::Entity* other, const Chaso::Vector3& contactPoint = {}) override {
        if (isDead_ || !other) return;

        Chaso::Entity* self = GetEntity();
        std::string myName = self ? self->GetName() : "";
        const BulletFaction& faction = FactionOf(self);
        std::string targetName = other->GetName();

        // 当たった瞬間をログで確認
        printf("[Collision] %s hit %s at (%.2f, %.2f, %.2f)\n",
               myName.c_str(), targetName.c_str(),
               contactPoint.x, contactPoint.y, contactPoint.z);

        // 当たり判定対象の確認 (タグによる疎結合化。対象は陣営ごとに違う)
        bool hitTarget = faction.IsDamageTarget(*other);
        bool hitTerrain = (other->GetTagInt("is_terrain", 0) == 1);
        // 宝箱などのアイテム。ダメージだけ積み、ポイント加算はアイテム側（TreasureChestScript）が行う
        bool hitItem = (faction.HitsItems() && (other->GetTagInt("is_item", 0) == 1));

        if (hitItem) {
            int pendingDmg = other->GetTagInt("pending_damage", 0);
            other->SetTag("pending_damage", pendingDmg + damage_);
            Die(DeathCause::Item);
        } else if (hitTarget) {
            // 相手の pending_damage に加算（実際の減算は相手側スクリプトが行う）
            int pendingDmg = other->GetTagInt("pending_damage", 0);
            other->SetTag("pending_damage", pendingDmg + damage_);

            // 敵に当てたらスコア +1（カメラに score_add を積む。毎回の全走査を避けるためカメラをキャッシュ）
            if (faction.ScoresOnHit()) {
                std::shared_ptr<Chaso::Entity> cam = cachedCamera_.lock();
                if (!cam || cam->IsPendingDestroy() || !cam->IsActive()) {
                    if (Chaso::Scene* scene = GetScene()) {
                        for (auto& pe : scene->GetEntities()) {
                            if (pe->HasComponent<Chaso::CameraComponent>()) {
                                cam = pe;
                                cachedCamera_ = cam;
                                break;
                            }
                        }
                    }
                }
                if (cam) {
                    int scoreAdd = cam->GetTagInt("score_add", 0);
                    cam->SetTag("score_add", scoreAdd + 1);
                }
            }
            Die(DeathCause::Target);
        } else if (hitTerrain) {
            // 地形に当たって消滅（エフェクトは Die() 内で出す）
            Die(DeathCause::Terrain);
        }
    }

private:
    static inline UnderwaterBulletTuning s_underwater; ///< 水中の挙動の調整値（全自機弾で共通。Inspector から調整）

    static constexpr float kDefaultLifetime = 3.0f; ///< 寿命の初期値（秒）
    static constexpr float kDefaultGravity = -3.0f; ///< 重力加速度の初期値（通常弾）
    static constexpr int kDefaultDamage = 1;        ///< ダメージの初期値（通常弾）

    /// @struct Params
    /// @brief 弾の調整値（全弾で共通。シーン JSON に保存でき、Inspector で調整する）
    /// @details 弾はプールで使い回され 1 発ごとの寿命も短いので、s_underwater と同じく static で共有する
    ///          （1 発の Inspector で変えた値が、以後に撃つ全弾に効く）。
    struct Params {
        float defaultSpeed = 40.0f;        ///< bullet_speed タグが無いときの初速（拡散弾・重い弾は弾種の既定値で上書き）
        float autoAimLift = 1.5f;          ///< 方向未指定の自機弾が最寄りの敵を狙うときの縦の初速
        float autoAimRange = 999.0f;       ///< 方向未指定の自機弾が狙う敵を探す範囲（XZ 平面の距離。m）
        float homingTurnBase = 2.0f;       ///< 追尾の曲がる速さ（撃った直後。rad/s）
        float homingTurnGrowth = 22.0f;    ///< 1 秒ごとに増える曲がる速さ（rad/s）
        float homingAccel = 25.0f;         ///< 追尾中の加速（m/s²）
        float homingMaxSpeed = 60.0f;      ///< 追尾中の最高速（m/s）
        float homingFallbackSpeed = 30.0f; ///< 追尾弾がほぼ止まっていたときに使う速さ（m/s）
    };
    /// @brief 弾の調整値（全弾で共通）
    /// @note Params は既定値付きの入れ子の型なので、定義（実体）はクラスの外に置く
    ///       （クラスの定義の途中では既定値を使った初期化ができないため）
    static Params s_params;

    /// @brief 弾の調整値の表（保存・読み込み・Inspector で共通に使う）
    /// @return 表
    static std::array<TuningTable::Field, 8> TuningFields_() {
        return {{
            {"defaultSpeed", &s_params.defaultSpeed, 0.5f, 1.0f, 200.0f, "速度タグが無いときの初速（通常弾）"},
            {"autoAimLift", &s_params.autoAimLift, 0.05f, 0.0f, 10.0f, "方向未指定の自機弾の縦の初速"},
            {"autoAimRange", &s_params.autoAimRange, 1.0f, 1.0f, 2000.0f, "方向未指定の自機弾が敵を探す範囲（m）"},
            {"homingTurnBase", &s_params.homingTurnBase, 0.05f, 0.0f, 20.0f, "追尾の曲がる速さ（撃った直後。rad/s）"},
            {"homingTurnGrowth", &s_params.homingTurnGrowth, 0.1f, 0.0f, 100.0f, "1 秒ごとに増える曲がる速さ（rad/s）"},
            {"homingAccel", &s_params.homingAccel, 0.5f, 0.0f, 200.0f, "追尾中の加速（m/s²）"},
            {"homingMaxSpeed", &s_params.homingMaxSpeed, 0.5f, 1.0f, 200.0f, "追尾中の最高速（m/s）"},
            {"homingFallbackSpeed", &s_params.homingFallbackSpeed, 0.5f, 1.0f, 200.0f, "止まりかけの追尾弾に使う速さ（m/s）"},
        }};
    }

    /// @brief 水中の挙動の調整値の表（float の項目だけ。burstBubbles は int なので OnImGui で個別に出す）
    /// @return 表
    static std::array<TuningTable::Field, 5> UnderwaterFields_() {
        return {{
            {"underwaterDrag", &s_underwater.drag, 0.05f, 0.0f, 20.0f, "水の抵抗。大きいほど水中で早く止まる"},
            {"underwaterGravityScale", &s_underwater.gravityScale, 0.01f, 0.0f, 2.0f, "水中での重力の倍率"},
            {"underwaterMinSpeed", &s_underwater.minSpeed, 0.1f, 0.0f, 40.0f, "この速さを下回ったら泡になって消える"},
            {"underwaterBubbleInterval", &s_underwater.bubbleInterval, 0.005f, 0.005f, 1.0f, "水中の泡の軌跡の間隔（秒）"},
            {"underwaterInkTrailInterval", &s_underwater.inkTrailInterval, 0.005f, 0.01f, 1.0f, "墨の尾を出す間隔（秒）"},
        }};
    }
    static constexpr int kBurstBubblesMax = 40; ///< Inspector で burstBubbles に設定できる上限

    // --- 当たり判定・数値計算 ---
    static constexpr float kColliderRadius = 1.0f; ///< コライダーが無いときに付ける球コライダーの半径
    static constexpr float kMinMoveSq = 0.001f;    ///< 1 フレームの移動距離の 2 乗がこれ以下なら命中判定をしない
    static constexpr float kSweepMargin = 1.0f;    ///< 候補を探す箱を、自分の半径に加えて広げる余裕（同じフレームで相手が動いた分。m）
    static constexpr float kFarDistance = 1.0e6f;  ///< カメラが無いとき・水の弾で使う十分遠い距離（演出を絞らない）
    static constexpr int kDefaultShootRadiusTag = 120;   ///< shoot_radius タグの既定値（100 倍の整数。1.2m）
    static constexpr float kShootRadiusTagScale = 100.0f; ///< shoot_radius タグを m に直すときに割る値
    static constexpr float kHomingMinDistance = 1e-3f; ///< 追尾先がこれより近いと向きを計算しない（m）
    static constexpr float kHomingMinAngle = 1e-4f;    ///< 向きの差がこれ以下なら曲げない（rad）
    static constexpr float kHomingMinLength = 1e-4f;   ///< 曲げた向きの長さがこれ以下なら正規化しない
    static constexpr float kHomingMinSpeed = 1.0f;     ///< 追尾弾がこれより遅いと向きが定まらないので homingFallbackSpeed を使う（m/s）

    // --- 飛行中の泡・墨の尾 ---
    static constexpr int kDiveBubbleCount = 3;          ///< 水に飛び込んだ瞬間に出す泡の数
    static constexpr float kDiveBubbleScale = 0.04f;    ///< 水に飛び込んだ瞬間に出す泡の大きさ
    static constexpr float kTrailBubbleScale = 0.05f;   ///< 水中の泡の軌跡の大きさ
    static constexpr float kInkTrailCloudScale = 0.12f; ///< 水中の墨の尾の煙の大きさ（InkScale を掛ける前）
    static constexpr float kInkTrailCloudAlpha = 0.5f;  ///< 水中の墨の尾の煙の不透明度
    static constexpr float kInkTrailCloudGrow = 1.0f;   ///< 水中の墨の尾の煙の膨らむ倍率

    // --- 消えるときの演出（SpawnSplash） ---
    /// @brief 墨の弾が消えるときに、命中（Target）か外れかで変える量
    struct InkBurstFx {
        int cloudCount;      ///< 水中：墨の煙の数
        float cloudAlpha;    ///< 水中：墨の煙の不透明度
        float cloudGrow;     ///< 水中：墨の煙の膨らむ倍率
        float airDropCount;  ///< 空中：墨の飛沫の数（InkScale・目の前で絞る前）
        float airDropImpact; ///< 空中：墨の飛沫の勢い
    };
    /// @brief 命中（Target）。当たったと見て分かるよう多め
    static constexpr InkBurstFx kInkHitFx = {
        .cloudCount = 4, .cloudAlpha = 0.7f, .cloudGrow = 1.2f, .airDropCount = 14.0f, .airDropImpact = 1.0f};
    /// @brief 外れ（Target 以外）
    static constexpr InkBurstFx kInkMissFx = {
        .cloudCount = 2, .cloudAlpha = 0.5f, .cloudGrow = 0.8f, .airDropCount = 6.0f, .airDropImpact = 0.6f};
    static constexpr float kUnderwaterInkCloudScale = 0.22f; ///< 水中で消える墨の煙の大きさ（InkScale・目の前で絞る前）
    static constexpr int kInkBurstBubbleDivisor = 3;         ///< 墨の弾が水中で消えるときの泡は水の弾の 1/3（煙が主役）
    static constexpr float kInkBurstBubbleScale = 0.04f;     ///< 墨の弾が水中で消えるときの泡の大きさ
    static constexpr float kWaterBurstBubbleScale = 0.06f;   ///< 水の弾が水中で消えるときの泡の大きさ
    static constexpr float kAirInkDropScale = 0.06f;         ///< 空中で消える墨の飛沫の大きさ（InkScale・目の前で絞る前）
    static constexpr int kAirWaterDroplets = 8;              ///< 空中で消える水の弾の水しぶきの粒の数
    static constexpr float kHitInkDropCount = 8.0f;          ///< 水面の近くで命中したときに上乗せする墨の飛沫の数
    static constexpr float kHitInkDropScale = 0.06f;         ///< 同・墨の飛沫の大きさ
    static constexpr float kHitInkDropImpact = 1.0f;         ///< 同・墨の飛沫の勢い
    static constexpr float kSurfaceBubbleScale = 0.05f;      ///< 水の弾が水面の近くで消えるときに添える泡の大きさ

    Chaso::Vector3 velocity_ = { 0.0f, 0.0f, 0.0f }; ///< 現在の速度（m/s）
    float lifetime_ = kDefaultLifetime;            ///< 寿命（秒）。bullet_lifetime タグで上書き
    float gravity_ = kDefaultGravity;              ///< 重力加速度（弾種で変わる）
    int damage_ = kDefaultDamage;                  ///< 命中で与えるダメージ（弾種で変わる）
    bool initialized_ = false;                     ///< タグから初期化済みか
    const BulletKind* kind_ = &NormalKind();       ///< 弾種（bullet_type タグから決まる振る舞い）
    bool isDead_ = false;                          ///< 消滅済みか（プールへ戻した）
    float elapsed_ = 0.0f;
    bool markedForDestroy_ = false;
    bool inWater_ = false;      ///< 空中から水に飛び込んで減速中か（自機弾のみ。水中で撃った弾は false のまま）
    float bubbleTimer_ = 0.0f;  ///< 水中の泡の軌跡を出すためのタイマー
    float trailTimer_ = 0.0f;   ///< 墨の弾が水中で墨の尾を出すためのタイマー
    Chaso::Vector3 baseScale_ = {1.0f, 1.0f, 1.0f}; ///< 撃ち手が決めた見た目の大きさ（墨の弾の広がり先）
    std::weak_ptr<Chaso::Entity> cachedCamera_;
    uint64_t homingTarget_ = 0;           ///< 追尾する敵の GUID（0 なら追尾しない）
    std::weak_ptr<Chaso::Entity> homingCache_;   ///< 追尾する敵（GUID から引いたものを覚えておく）
    uint32_t bombSerial_ = 0;             ///< 生まれたときの大墨の通し番号（敵弾が大墨で消えるかの判定）

    /// @brief 追尾弾の向きを狙った敵へ曲げる（曲がる速さは撃ってからの時間とともに上がる）
    /// @param scene 敵を探すシーン
    /// @param deltaTime 経過秒数
    /// @details 敵が倒れた・消えたら追尾をやめ、そのまま真っすぐ飛ぶ。
    ///          最初はゆるく曲げて扇状に広がる軌跡を見せ、だんだん鋭く曲げて確実に当てる。
    void SteerTowardTarget(Chaso::Scene* scene, float deltaTime) {
        std::shared_ptr<Chaso::Entity> target = homingCache_.lock();
        if (!target) {
            target = scene->FindEntityByGuid(homingTarget_);
            homingCache_ = target;
        }
        if (!target || !target->IsActive() || target->IsPendingDestroy() || target->GetTagInt("is_enemy", 0) != 1) {
            homingTarget_ = 0;
            return;
        }
        auto* tr = GetComponent<Chaso::TransformComponent>();
        auto* ttr = target->GetComponent<Chaso::TransformComponent>();
        if (!tr || !ttr) return;

        // 狙う点はコライダーの中心（モデルの足もとではなく体の真ん中）
        Chaso::Vector3 aim = ttr->position;
        if (auto* col = target->GetComponent<Chaso::ColliderComponent>()) {
            aim = {aim.x + col->center.x * ttr->scale.x, aim.y + col->center.y * ttr->scale.y,
                   aim.z + col->center.z * ttr->scale.z};
        }
        Chaso::Vector3 to = {aim.x - tr->position.x, aim.y - tr->position.y, aim.z - tr->position.z};
        const float dist = std::sqrt(to.x * to.x + to.y * to.y + to.z * to.z);
        if (dist < kHomingMinDistance) return;
        to = {to.x / dist, to.y / dist, to.z / dist};

        float speed = std::sqrt(velocity_.x * velocity_.x + velocity_.y * velocity_.y + velocity_.z * velocity_.z);
        if (speed < kHomingMinSpeed) speed = s_params.homingFallbackSpeed;
        Chaso::Vector3 dir = {velocity_.x / speed, velocity_.y / speed, velocity_.z / speed};

        // 角度差を求め、今フレームで曲げられる分だけ寄せる
        const float turnRate = s_params.homingTurnBase + s_params.homingTurnGrowth * elapsed_; // rad/s
        const float d = std::clamp(dir.x * to.x + dir.y * to.y + dir.z * to.z, -1.0f, 1.0f);
        const float angle = std::acos(d);
        if (angle > kHomingMinAngle) {
            const float k = (std::min)(1.0f, turnRate * deltaTime / angle);
            Chaso::Vector3 nd = {dir.x + (to.x - dir.x) * k, dir.y + (to.y - dir.y) * k, dir.z + (to.z - dir.z) * k};
            const float l = std::sqrt(nd.x * nd.x + nd.y * nd.y + nd.z * nd.z);
            if (l > kHomingMinLength) dir = {nd.x / l, nd.y / l, nd.z / l};
        }
        // 少しずつ加速して、逃げる敵にも追いつく
        speed = (std::min)(speed + s_params.homingAccel * deltaTime, s_params.homingMaxSpeed);
        velocity_ = {dir.x * speed, dir.y * speed, dir.z * speed};
    }

    /// @brief エンティティ名とタグから弾種・速度・寿命・飛行方向を決める（初回更新時）
    /// @param self 弾のエンティティ
    /// @param myPos 弾の現在位置（狙いの基準）
    void InitializeFromTags(Chaso::Entity& self, const Chaso::Vector3& myPos) {
        std::string name = self.GetName();
        // 弾種（0:normal / 1:spread / 2:heavy）。未知の値なら今の弾種（新規・再利用とも通常弾）のまま
        if (const BulletKind* kind = FindBulletKind(self.GetTagInt("bullet_type", 0))) {
            kind_ = kind;
        }

        // タグは整数しか持てないため、速度・寿命は 10 倍した値で受け取り 1/10 して使う
        float baseSpeed = s_params.defaultSpeed;
        int speedTag = self.GetTagInt("bullet_speed", 0);
        if (speedTag > 0) baseSpeed = TagCodec::FromDeci(speedTag);

        // 弾種ごとのダメージ・重力・既定速度（速度タグ指定があればそちらを優先）
        kind_->ApplyStats(damage_, gravity_, baseSpeed, speedTag != 0);
        // 自機の反撃ボーナス（墨隠れの直前回避のあと。RailShooterController が毎発書く）
        damage_ += (std::max)(0, self.GetTagInt("damage_bonus", 0));

        int lifeTag = self.GetTagInt("bullet_lifetime", 0);
        if (lifeTag > 0) lifetime_ = TagCodec::FromDeci(lifeTag);

        // 追尾先（自機の追尾弾だけ。毎発 RailShooterController が書く）。追尾弾は重力を受けない
        homingTarget_ = (name == "PlayerBullet") ? PlayerActions::GetHomingTarget(self) : 0;
        if (homingTarget_ != 0) gravity_ = 0.0f;
        // 生まれたときの大墨の通し番号（敵弾が大墨で消えるかの判定に使う）
        bombSerial_ = PlayerActions::BombSerial();

        // 飛行方向は弾種ごとの規則で dir_x/y/z タグから決める。
        // 決まらなかった自機弾（方向未指定）は最寄りの "Enemy" を狙う
        if (name == "PlayerBullet" || name == "EnemyBullet") {
            const bool isPlayerBullet = (name == "PlayerBullet");
            const bool aimed = kind_->AimFromTags(self, isPlayerBullet, baseSpeed, velocity_);
            if (!aimed && isPlayerBullet && velocity_.x == 0.0f && velocity_.z == 0.0f) {
                SetVelocityTowardTarget("Enemy", baseSpeed, "player", myPos);
            }
        }
    }

    /// @brief このフレームの移動線分（from→to）の近くに自機の弾があれば、両方を消す
    /// @details 砲弾と自機の弾はどちらも速いので、点どうしの距離ではなく
    ///          自分の移動線分との距離で見る（すれ違いの取りこぼし防止）。
    /// @param scene 自機の弾を探すシーン
    /// @param self 自分（敵弾）のエンティティ。"shoot_radius" タグ（100 倍の整数、既定 120）で判定半径を決める
    /// @param from このフレームの移動開始位置
    /// @param to このフレームの移動後の位置
    /// @return 撃ち落とされたら true（自分は Die 済み）
    bool TryShootDown(Chaso::Scene* scene, Chaso::Entity* self, const Chaso::Vector3& from, const Chaso::Vector3& to) {
        const float radius = static_cast<float>(self->GetTagInt("shoot_radius", kDefaultShootRadiusTag)) / kShootRadiusTagScale;
        if (radius <= 0.0f) return false;
        const Chaso::Vector3 seg = { to.x - from.x, to.y - from.y, to.z - from.z };
        const float segLenSq = seg.x * seg.x + seg.y * seg.y + seg.z * seg.z;

        for (auto& e : scene->GetEntities()) {
            if (!e || !e->IsActive() || e->IsPendingDestroy()) continue;
            if (e->GetName() != "PlayerBullet") continue;
            auto* ptr = e->GetComponent<Chaso::TransformComponent>();
            if (!ptr) continue;

            // 自機の弾から線分への最近点（t を 0〜1 にクランプ）を求め、距離が半径以内か判定する
            float t = 0.0f;
            if (segLenSq > kEpsilon) {
                t = ((ptr->position.x - from.x) * seg.x + (ptr->position.y - from.y) * seg.y +
                     (ptr->position.z - from.z) * seg.z) / segLenSq;
                t = (std::max)(0.0f, (std::min)(1.0f, t));
            }
            const float dx = ptr->position.x - (from.x + seg.x * t);
            const float dy = ptr->position.y - (from.y + seg.y * t);
            const float dz = ptr->position.z - (from.z + seg.z * t);
            if (dx * dx + dy * dy + dz * dz > radius * radius) continue;

            // 自機の弾はプールへ戻す（再利用時に reused タグで初期化される）
            e->SetActive(false);

            // 弾き返し：撃った船へ自機が墨弾を返す（RailShooterController が受け取る）
            PlayerActions::PushDeflect({from.x + seg.x * t, from.y + seg.y * t, from.z + seg.z * t},
                                       PlayerActions::GetOwner(*self));

            // スコア加算（墨玉の撃ち落としと同じく +1）
            std::shared_ptr<Chaso::Entity> cam = cachedCamera_.lock();
            if (!cam || cam->IsPendingDestroy() || !cam->IsActive()) {
                cam = nullptr;
                for (auto& pe : scene->GetEntities()) {
                    if (pe && pe->HasComponent<Chaso::CameraComponent>()) { cam = pe; cachedCamera_ = pe; break; }
                }
            }
            if (cam) cam->SetTag("score_add", cam->GetTagInt("score_add", 0) + 1);

            // 撃ち落とした位置で水しぶき
            if (auto* tr = GetComponent<Chaso::TransformComponent>()) {
                tr->position = { from.x + seg.x * t, from.y + seg.y * t, from.z + seg.z * t };
            }
            Die(DeathCause::ShotDown);
            return true;
        }
        return false;
    }

    /// @brief 指定名のエンティティのうち XZ 平面で最も近いものへ向けて速度を設定する
    /// @param targetName 狙う対象のエンティティ名
    /// @param speed 水平方向の速さ
    /// @param ownerName 撃ち手の名前（現状未使用）
    /// @param myPos 弾の現在位置
    /// @note 対象が見つからなければ +Z 方向に飛ばす。縦方向には常に autoAimLift（既定 1.5）を与える
    void SetVelocityTowardTarget(const std::string& targetName, float speed,
                                  const std::string& ownerName, const Chaso::Vector3& myPos) {
        (void)ownerName;
        Chaso::Scene* scene = GetScene();
        if (!scene) return;

        // 対象が見つからなかったときの既定方向（+Z）
        Chaso::Vector3 aimDir = { 0.0f, 0.0f, 1.0f };

        // 距離 autoAimRange（既定 999）未満で最も近い対象を探す
        float nearestDist = s_params.autoAimRange;
        for (auto& e : scene->GetEntities()) {
            if (e->GetName() == targetName && !e->IsPendingDestroy() && e->IsActive()) {
                auto* eTr = e->GetComponent<Chaso::TransformComponent>();
                if (eTr) {
                    float dx = eTr->position.x - myPos.x;
                    float dz = eTr->position.z - myPos.z;
                    float d = std::sqrt(dx * dx + dz * dz);
                    if (d < nearestDist && d > kMinNormalizeLength) {
                        nearestDist = d;
                        aimDir = { dx / d, 0.0f, dz / d };
                    }
                }
            }
        }

        velocity_ = { aimDir.x * speed, s_params.autoAimLift, aimDir.z * speed };
    }

    /// @brief 弾を破棄済みとしてマークし、非アクティブ化する（水しぶきは出さない）
    void DestroyBullet() {
        if (markedForDestroy_) return;
        markedForDestroy_ = true;

        Chaso::Entity* self = GetEntity();
        if (self) {
            self->SetActive(false);
            // エンティティを再利用するため、削除やメッシュの解放はしない
        }
    }

    uint64_t effectsFolderGuid_ = 0;

    /// @brief エフェクト用の "Effects" フォルダエンティティを取得する（無ければ作成）
    /// @param scene 検索・作成先のシーン
    /// @return フォルダエンティティの GUID（一度見つけたらキャッシュを返す）
    uint64_t GetEffectsFolder(Chaso::Scene* scene) {
        if (effectsFolderGuid_ != 0) return effectsFolderGuid_;
        for (auto& e : scene->GetEntities()) {
            if (e->GetName() == "Effects" && e->IsFolder()) {
                effectsFolderGuid_ = e->Guid();
                return effectsFolderGuid_;
            }
        }
        auto folder = scene->CreateEntity("Effects");
        folder->SetIsFolder(true);
        effectsFolderGuid_ = folder->Guid();
        return effectsFolderGuid_;
    }

    /// @brief 消滅位置にエフェクトを出す
    /// @details 消えた高さで 3 通りに分ける。
    ///            水中        : 水の弾は泡がまとめて弾ける。墨の弾は墨の煙が広がる（命中なら多め）
    ///            水面の近く  : 水面の波としぶき（heavy は水柱）。墨の弾は水面に墨も落とす
    ///            空中（kSurfaceEffectMaxHeight より上）: 飛沫だけ。以前は空中で当てても真下の水面に
    ///                          波紋が立っていたので、水面には何も出さない
    ///          墨の弾は命中（Target）とそれ以外で量を変え、当たったかどうかが見て分かるようにする。
    ///          空中で飛び散った墨の粒は、水面に落ちた所に墨の点を残す（エンジンの InkDrop が行う）。
    ///
    ///          目の前（カメラの近く）では量と大きさを絞る（NearCameraFactor）。以前は目の前の敵に当てると
    ///          大きな球が画面を覆い、敵も照準も見えなくなっていた。空中では煙の球はそもそも出さない
    ///          （タコの墨玉を撃ち落としたときの演出 SpawnInkBurst で一度同じ問題を踏んで、飛沫だけにしている）。
    /// @param pos 消滅位置（ワールド座標）
    /// @param cause 消えた理由
    void SpawnSplash(const Chaso::Vector3& pos, DeathCause cause) {
        const bool ink = FactionOf(GetEntity()).IsInk();
        const bool hit = (cause == DeathCause::Target);
        const float s = kind_->InkScale();
        const InkBurstFx& fx = hit ? kInkHitFx : kInkMissFx;
        const float camDist = ink ? CameraDistance(pos) : kFarDistance;
        const float closeness = NearCameraFactor(camDist);

        // --- 水中 ---
        if (pos.y < 0.0f) {
            if (ink) {
                if (camDist >= kInkCloudMinCameraDistance) {
                    SpawnInkClouds(pos, fx.cloudCount, kUnderwaterInkCloudScale * s * kNearCloudSize.At(closeness),
                                   fx.cloudAlpha, fx.cloudGrow);
                }
                SpawnBubbleParticles(pos, s_underwater.burstBubbles * kind_->BurstBubbleMultiplier() / kInkBurstBubbleDivisor,
                                     kInkBurstBubbleScale);
            } else {
                SpawnBubbleParticles(pos, s_underwater.burstBubbles * kind_->BurstBubbleMultiplier(), kWaterBurstBubbleScale);
            }
            return;
        }

        // --- 空中 ---
        if (pos.y > kSurfaceEffectMaxHeight) {
            if (ink) {
                const float count = fx.airDropCount * s * kNearCount.At(closeness);
                SpawnInkDroplets(pos, static_cast<int>(std::lround(count)), kAirInkDropScale * s * kNearSize.At(closeness),
                                 fx.airDropImpact);
            } else {
                SpawnWaterDroplets(pos, kAirWaterDroplets);
            }
            return;
        }

        // --- 水面の近く ---
        SpawnSurfaceSplash(pos);
        if (ink) {
            if (hit) { // 命中の上乗せ
                SpawnInkDroplets(pos, static_cast<int>(std::lround(kHitInkDropCount * s * kNearCount.At(closeness))),
                                 kHitInkDropScale * s * kNearSize.At(closeness), kHitInkDropImpact);
            }
        } else {
            SpawnBubbleParticles(pos, kind_->SurfaceBubbleCount(), kSurfaceBubbleScale);
        }
    }

    /// @brief 水面の波と水しぶき（heavy は水柱）を出す（泡は出さない）
    /// @param pos 出す位置（ワールド座標）
    /// @details 波・しぶきの出し方は弾種（BulletKind）に任せる。墨の弾は水面に墨も落とす。
    void SpawnSurfaceSplash(const Chaso::Vector3& pos) {
        Chaso::Scene* scene = GetScene();
        if (!scene) return;
        if (FactionOf(GetEntity()).IsInk()) {
            kind_->SpawnInkSurfaceEffect(pos, NearCameraFactor(CameraDistance(pos)));
        } else {
            kind_->SpawnSurfaceEffect(pos);
        }
    }

    /// @brief カメラ（自機）のエンティティを取得する（見つけたらキャッシュする）
    /// @return カメラ。見つからなければ nullptr
    std::shared_ptr<Chaso::Entity> FindCamera() {
        std::shared_ptr<Chaso::Entity> cam = cachedCamera_.lock();
        if (cam && !cam->IsPendingDestroy() && cam->IsActive()) return cam;
        cam = nullptr;
        if (Chaso::Scene* scene = GetScene()) {
            for (auto& pe : scene->GetEntities()) {
                if (pe && pe->HasComponent<Chaso::CameraComponent>()) {
                    cam = pe;
                    cachedCamera_ = pe;
                    break;
                }
            }
        }
        return cam;
    }

    /// @brief カメラから pos までの距離
    /// @param pos 調べる位置（ワールド座標）
    /// @return 距離（m）。カメラが見つからなければ十分大きな値（演出を絞らない）
    float CameraDistance(const Chaso::Vector3& pos) {
        std::shared_ptr<Chaso::Entity> cam = FindCamera();
        if (!cam) return kFarDistance;
        auto* ctr = cam->GetComponent<Chaso::TransformComponent>();
        if (!ctr) return kFarDistance;
        const float dx = pos.x - ctr->position.x;
        const float dy = pos.y - ctr->position.y;
        const float dz = pos.z - ctr->position.z;
        return std::sqrt(dx * dx + dy * dy + dz * dz);
    }
};

WaterBullet::Params WaterBullet::s_params; ///< 弾の調整値の実体（既定値は Params の各メンバーの初期値）

REGISTER_SCRIPT(WaterBullet)
