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
#include <array>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <memory>

#if RC_ENABLE_IMGUI
#include "imgui/imgui.h"
#endif

#include "EnemyBaseScript.h"
#include "Game/Framework/EntityPool.h"
#include "Game/Framework/PlayerActions.h"
#include "Game/Framework/WaterRipple.h"
#include "Game/Framework/TuningTable.h"
#include "Game/Framework/TagCodec.h"

/// @brief 水面の汎用敵 AI。初期位置の左右を往復しながらカメラを向き、水弾を撃つ
/// @details 空中にいる間は落下し、着水時に水しぶきを出す。撃破後は沈んでいく。
///
///          「生存中」と「撃破後」の切り替えは基底 DamageableScript の Template Method
///          （OnUpdateAlive / OnUpdateDefeated）に任せている。以前は OnUpdate の中で
///          `if (isDead) { ... return; }` と分岐していたが、分岐の責任を基底へ移したことで、
///          このクラスは「それぞれの状態で何をするか」だけを書けばよくなった。
///          生存中の行動は「往復しながら撃つ」の 1 通りしかなく、空中／水面も高さで決まる
///          一時的な条件にすぎないため、State Pattern にはしていない（状態クラスに分けても
///          遷移が無く、かえって読みにくくなるため）。
class EnemyAI : public EnemyBaseScript {
public:
    /// @brief インスペクタに基底の HP と移動・射撃パラメータの編集欄を表示する
    void OnImGui() override {
        EnemyBaseScript::OnImGui();
        TuningTable::Draw(TuningFields_(), "EnemyAI");
    }

protected:
    /// @brief 基底の項目に、調整値の表を足して JSON へ書き出す
    /// @return 書き出した json
    nlohmann::json Serialize() override {
        nlohmann::json j = EnemyBaseScript::Serialize();
        TuningTable::Save(j, TuningFields_());
        return j;
    }

    /// @brief 基底の項目と調整値の表を JSON から読み込む
    /// @param j 読み込み元
    void Deserialize(const nlohmann::json& j) override {
        EnemyBaseScript::Deserialize(j);
        TuningTable::Load(j, TuningFields_());
    }

    /// @brief 基底の初期化を行い、射撃タイマーと往復角を初期化する
    void OnCreate() override {
        EnemyBaseScript::OnCreate();
        std::cout << "[EnemyAI] OnCreate\n";
        shootTimer_ = p_.shootInterval * p_.firstShotRatio; // 初弾は短めの待ち時間で撃つ
        strafeAngle_ = 0.0f;
    }

    /// @brief 撃破後の処理。重力で沈めるだけにして、移動・射撃は行わない
    /// @param deltaTime 前フレームからの経過秒数
    void OnUpdateDefeated(float deltaTime) override {
        auto* tr = GetComponent<Chaso::TransformComponent>();
        if (!tr) return;

        float prevY = tr->position.y;

        verticalVel_ -= p_.gravity * deltaTime; // 沈む時の重力（水中の抵抗は考えず通常の重力）
        tr->position.y += verticalVel_ * deltaTime;
        // 空中から水面に落ちた時だけ水しぶきを上げる
        if (prevY > p_.splashHeight && tr->position.y <= p_.splashHeight) {
            float impactSpeed = std::abs(verticalVel_);
            WaterRipple::SpawnLandingSplash({tr->position.x, 0.0f, tr->position.z}, impactSpeed, p_.weight);
        }
    }

    /// @brief 生存中の処理。落下・着水処理、左右往復移動、カメラへの向き合わせ、水面波の発生、射撃を行う
    /// @param deltaTime 前フレームからの経過秒数
    void OnUpdateAlive(float deltaTime) override {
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

        Chaso::Scene* scene = GetScene();
        if (!scene) return;

        // 狙う対象のカメラを探す。毎フレームの全走査を避けるため見つけたものはキャッシュする
        std::shared_ptr<Chaso::Entity> mainCamera = cachedTarget_.lock();
        if (!mainCamera || mainCamera->IsPendingDestroy() || !mainCamera->IsActive()) {
            mainCamera = nullptr;
            for (auto& e : scene->GetEntities()) {
                if (e->HasComponent<Chaso::CameraComponent>()) {
                    mainCamera = e;
                    cachedTarget_ = mainCamera;
                    break;
                }
            }
        }
        if (!mainCamera) return;

        auto* camTr = mainCamera->GetComponent<Chaso::TransformComponent>();
        if (!camTr) return;

        // 往復移動の中心として、最初の更新時の位置を覚えておく
        if (firstUpdate_) {
            initialPos_ = tr->position;
            firstUpdate_ = false;
        }

        Chaso::Vector3 toCam = {
            camTr->position.x - tr->position.x,
            camTr->position.y - tr->position.y,
            camTr->position.z - tr->position.z
        };
        float distToCam = std::sqrt(toCam.x * toCam.x + toCam.z * toCam.z); // 水平距離のみ

        // 初期位置を中心に X 方向へ sin で左右往復する。
        // 目標点との差に比例して寄せることで、急な位置の跳びを抑える
        strafeAngle_ += deltaTime * p_.moveSpeed * p_.strafePhaseScale;
        float targetX = initialPos_.x + std::sin(strafeAngle_) * p_.strafeAmplitude;
        float targetZ = initialPos_.z;

        float moveX = (targetX - tr->position.x) * deltaTime * p_.followGain;
        float moveZ = (targetZ - tr->position.z) * deltaTime * p_.followGain;

        tr->position.x += moveX;
        tr->position.z += moveZ;

        // カメラの方向を向く（距離がほぼ 0 のときは atan2 が不安定なので回さない）
        if (distToCam > kMinDistance) {
            tr->rotation.y = std::atan2(toCam.x, toCam.z);
        }

        // 移動したら水面に波を立てる。前位置に負・現位置に正の波源を置いて進行方向の航跡を作る。
        if (std::abs(moveX) > kMinMove || std::abs(moveZ) > kMinMove) {
            float velocity = std::sqrt(moveX * moveX + moveZ * moveZ) / deltaTime;

            WaterRipple::AddWake(prevPosition_, tr->position, velocity * p_.wakeStrength, p_.wakeRadius);
        }
        prevPosition_ = tr->position;

        // 射撃。カメラが射程内のときだけ撃つ。
        // 次弾までの間隔を sin で揺らし、複数体の射撃タイミングが揃わないようにする
        shootTimer_ -= deltaTime;
        if (shootTimer_ <= 0.0f && distToCam < p_.shootRange) {
            ShootAt(tr->position, camTr->position);
            shootTimer_ = p_.shootInterval + (std::sin(strafeAngle_ * p_.shootJitterFreq) * p_.shootJitter);
        }
    }

    /// @brief 描画処理（基底の処理をそのまま呼ぶ）
    void OnRender() override {
        EnemyBaseScript::OnRender();
    }

    /// @brief 破棄時にログを出す
    void OnDestroy() override {
        std::cout << "[EnemyAI] OnDestroy\n";
    }

private:
    static constexpr float kMinDistance = 0.01f; ///< これより近いと向き・方向を計算しない（atan2 / 正規化が不安定）
    static constexpr float kMinMove = 0.001f;    ///< 1 フレームの移動がこれ以下なら航跡を立てない
    static constexpr Chaso::Vector4 kBulletColor = {1.0f, 0.2f, 0.2f, 0.85f}; ///< 敵弾と分かる赤みの半透明

    /// @struct Params
    /// @brief 調整値（シーン JSON に保存し、Inspector で調整する）
    struct Params {
        float moveSpeed = 3.0f;        ///< 左右往復の速さ（往復角の進む速さに掛かる係数）
        float strafePhaseScale = 0.5f; ///< moveSpeed を往復角の速さ（rad/秒）に直す係数
        float strafeAmplitude = 8.0f;  ///< 左右往復の振れ幅（m）
        float followGain = 2.0f;       ///< 目標点へ寄せる強さ（1/秒）
        float shootInterval = 1.5f;    ///< 射撃間隔の基準秒数
        float firstShotRatio = 0.5f;   ///< 初弾までの待ち時間（射撃間隔に対する割合）
        float shootJitter = 0.5f;      ///< 射撃間隔の揺らぎの幅（秒）
        float shootJitterFreq = 3.0f;  ///< 揺らぎの速さ（往復角に掛ける倍率）
        float shootRange = 60.0f;      ///< この水平距離以内のカメラだけ撃つ（m）
        float bulletSpeed = 10.0f;     ///< 水弾の速度
        float muzzleForward = 1.5f;    ///< 弾を出す位置の前方オフセット（自分にめり込まないように）
        float muzzleUp = 0.5f;         ///< 弾を出す位置の上方オフセット
        float bulletScale = 0.25f;     ///< 弾の見た目の大きさ
        float bulletRadius = 1.0f;     ///< 弾の当たり判定の半径
        float preferredDist = 15.0f;   ///< プレイヤーとの希望距離（現状の移動処理では未使用）
        float weight = 5.0f;           ///< 着水時の水しぶき計算に使う重さ
        float gravity = 9.8f;          ///< 落下・沈降の重力加速度
        float splashHeight = 0.1f;     ///< この高さより上から水面へ落ちたら水しぶきを出す
        float wakeStrength = 0.02f;    ///< 航跡の強さ（速さに掛ける係数）
        float wakeRadius = 0.035f;     ///< 航跡の半径（水面 UV）
    };
    Params p_; ///< 調整値

    /// @brief 調整値の表（保存・読み込み・Inspector で共通に使う）
    /// @return 表
    std::array<TuningTable::Field, 20> TuningFields_() {
        return {{
            {"moveSpeed", &p_.moveSpeed, 0.1f, 0.1f, 20.0f, "左右往復の速さ"},
            {"strafePhaseScale", &p_.strafePhaseScale, 0.01f, 0.0f, 5.0f, nullptr},
            {"strafeAmplitude", &p_.strafeAmplitude, 0.1f, 0.0f, 40.0f, "左右往復の振れ幅（m）"},
            {"followGain", &p_.followGain, 0.05f, 0.0f, 20.0f, "目標点へ寄せる強さ"},
            {"shootInterval", &p_.shootInterval, 0.05f, 0.1f, 5.0f, "射撃間隔（秒）"},
            {"firstShotRatio", &p_.firstShotRatio, 0.01f, 0.0f, 2.0f, "初弾までの待ち（間隔に対する割合）"},
            {"shootJitter", &p_.shootJitter, 0.01f, 0.0f, 2.0f, "射撃間隔の揺らぎ（秒）"},
            {"shootJitterFreq", &p_.shootJitterFreq, 0.05f, 0.0f, 10.0f, nullptr},
            {"shootRange", &p_.shootRange, 0.5f, 1.0f, 200.0f, "射程（m）"},
            {"bulletSpeed", &p_.bulletSpeed, 0.1f, 1.0f, 50.0f, nullptr},
            {"muzzleForward", &p_.muzzleForward, 0.05f, 0.0f, 5.0f, nullptr},
            {"muzzleUp", &p_.muzzleUp, 0.05f, -2.0f, 5.0f, nullptr},
            {"bulletScale", &p_.bulletScale, 0.01f, 0.05f, 2.0f, nullptr},
            {"bulletRadius", &p_.bulletRadius, 0.05f, 0.1f, 5.0f, "弾の当たり判定の半径"},
            {"preferredDist", &p_.preferredDist, 0.5f, 5.0f, 40.0f, nullptr},
            {"weight", &p_.weight, 0.1f, 0.1f, 50.0f, "着水しぶきの重さ"},
            {"gravity", &p_.gravity, 0.1f, 0.0f, 50.0f, nullptr},
            {"splashHeight", &p_.splashHeight, 0.01f, 0.0f, 2.0f, nullptr},
            {"wakeStrength", &p_.wakeStrength, 0.001f, 0.0f, 0.2f, nullptr},
            {"wakeRadius", &p_.wakeRadius, 0.001f, 0.0f, 0.2f, nullptr},
        }};
    }

    // --- 実行時の状態 ---
    float shootTimer_ = 0.0f;                       ///< 次弾までの残り秒数
    float strafeAngle_ = 0.0f;                      ///< 左右往復の位相(rad)
    Chaso::Vector3 initialPos_ = {0.0f, 0.0f, 0.0f};   ///< 往復の中心（最初の更新時の位置）
    Chaso::Vector3 prevPosition_ = {0.0f, 0.0f, 0.0f}; ///< 前フレームの位置（航跡の波源に使う）
    bool firstUpdate_ = true;                       ///< まだ initialPos_ を記録していないか
    float verticalVel_ = 0.0f;                      ///< 落下・沈降の縦速度
    std::weak_ptr<Chaso::Entity> cachedTarget_;            ///< 狙う対象（カメラ）のキャッシュ

    uint64_t enemyBulletsFolderGuid_ = 0; ///< "EnemyBullets" フォルダの GUID キャッシュ
    uint64_t effectsFolderGuid_ = 0;      ///< "Effects" フォルダの GUID キャッシュ

    /// @brief 敵弾の Object Pool
    /// @details 弾は毎秒のように出ては消えるため、毎回 Entity を作ると生成・破棄のコストと
    ///          GPU リソースの確保が積み重なる。以前はここで「非アクティブな EnemyBullet を探して
    ///          再利用」を手書きしていたが、ShipEnemyScript・自機弾と同じ処理が重複していたので
    ///          共通の EntityPool に取り出し規則を任せた（プールは船の砲弾と共有）。
    EntityPool bulletPool_{"EnemyBullet"};

    /// @brief 敵弾をまとめるフォルダ "EnemyBullets" の GUID を取得する（無ければ作る）
    /// @param scene 検索・生成先のシーン
    /// @return フォルダエンティティの GUID（一度取得したらキャッシュする）
    uint64_t GetEnemyBulletsFolder(Chaso::Scene* scene) {
        if (enemyBulletsFolderGuid_ != 0) return enemyBulletsFolderGuid_;
        for (auto& e : scene->GetEntities()) {
            if (e->GetName() == "EnemyBullets" && e->IsFolder()) {
                enemyBulletsFolderGuid_ = e->Guid();
                return enemyBulletsFolderGuid_;
            }
        }
        auto folder = scene->CreateEntity("EnemyBullets");
        folder->SetIsFolder(true);
        enemyBulletsFolderGuid_ = folder->Guid();
        return enemyBulletsFolderGuid_;
    }

    /// @brief エフェクトをまとめるフォルダ "Effects" の GUID を取得する（無ければ作る）
    /// @param scene 検索・生成先のシーン
    /// @return フォルダエンティティの GUID（一度取得したらキャッシュする）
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

    /// @brief 指定位置から目標へ向けて水弾を 1 発撃つ
    /// @param origin 発射元の位置（自身の位置）
    /// @param target 狙う位置（カメラの位置）
    /// @note 弾は bulletPool_ から取り出す（非アクティブな "EnemyBullet" があれば再利用、無ければ新規生成）。
    void ShootAt(const Chaso::Vector3& origin, const Chaso::Vector3& target) {
        Chaso::Scene* scene = GetScene();
        if (!scene) return;

        // 目標への単位方向ベクトルを求める（近すぎる場合は撃たない）
        Chaso::Vector3 dir = {
            target.x - origin.x,
            target.y - origin.y,
            target.z - origin.z
        };
        float len = std::sqrt(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
        if (len < kMinDistance) return;
        dir.x /= len;
        dir.y /= len;
        dir.z /= len;

        // 弾エンティティをプールから取り出す
        EntityPool::Lease lease = bulletPool_.Acquire(*scene);
        std::shared_ptr<Chaso::Entity> bullet = lease.entity;
        const bool isNew = lease.isNew;
        if (!bullet) return;

        // 自身にめり込まないよう、少し前方・上方から発射する
        auto* tr = bullet->GetComponent<Chaso::TransformComponent>();
        if (!tr) tr = &bullet->AddComponent<Chaso::TransformComponent>();
        tr->position = { origin.x + dir.x * p_.muzzleForward, origin.y + p_.muzzleUp, origin.z + dir.z * p_.muzzleForward };
        bullet->SetParentGuid(GetEnemyBulletsFolder(scene));
        tr->scale = { p_.bulletScale, p_.bulletScale, p_.bulletScale };

        auto* pm = bullet->GetComponent<Chaso::PrimitiveMeshComponent>();
        if (!pm) {
            pm = &bullet->AddComponent<Chaso::PrimitiveMeshComponent>();
            pm->type = Chaso::PrimitiveType::Sphere;
            pm->meshHandle = Chaso::GenerateSphere(1.0f);
        } else if (pm->meshHandle < 0) {
            pm->meshHandle = Chaso::GenerateSphere(1.0f);
        }
        // 水の質感で描く（以前は DataDrivenScene がエンティティ名で判定していた）
        pm->drawStyle = Chaso::PrimitiveDrawStyle::Water;

        // 敵弾と分かるよう赤みがかった半透明の水色にする
        if (pm->meshHandle >= 0) {
            if (auto* mat = Chaso::GetPrimitiveMeshMaterialPtr(pm->meshHandle)) {
                mat->color = kBulletColor;
            }
        }

        // 当たり判定（トリガー）と弾の挙動スクリプトを付ける。再利用時は既存のものを使う
        auto* col = bullet->GetComponent<Chaso::ColliderComponent>();
        if (!col) col = &bullet->AddComponent<Chaso::ColliderComponent>();
        col->shape = Chaso::ColliderComponent::Shape::Sphere;
        col->radius = p_.bulletRadius;
        col->isTrigger = true;

        auto* nsc = bullet->GetComponent<Chaso::NativeScriptComponent>();
        if (!nsc) {
            nsc = &bullet->AddComponent<Chaso::NativeScriptComponent>();
            nsc->AddScript("WaterBullet");
            nsc->SetScene(scene);
            if (GetSceneContext()) nsc->SetSceneContext(GetSceneContext());
        }

        // 弾の向き・速度を WaterBullet へタグで渡す（タグは int なので固定小数にする。倍率は TagCodec）
        bullet->SetTag("dir_x", TagCodec::ToMilli(dir.x));
        bullet->SetTag("dir_y", TagCodec::ToMilli(dir.y));
        bullet->SetTag("dir_z", TagCodec::ToMilli(dir.z));
        bullet->SetTag("bullet_speed", TagCodec::ToDeci(p_.bulletSpeed));
        // プールは船と共有。船の砲弾で立てた「撃ち落とせる」印を持ち越さない
        bullet->ClearTag("shootable");
        // 撃ち手も書き直す（船の砲弾として使われたときの撃ち手を持ち越さない）
        if (Chaso::Entity* me = GetEntity()) PlayerActions::SetOwner(*bullet, me->Guid());

        if (isNew) {
            scene->InitDynamicEntityRuntime(*bullet);
        }

        // 即座に PrimitiveMesh の Transform を同期して原点でのチラつきを防ぐ
        if (pm->meshHandle >= 0) {
            if (auto* pmTr = Chaso::GetPrimitiveMeshTransformPtr(pm->meshHandle)) {
                pmTr->scale = tr->scale;
                pmTr->rotation = tr->rotation;
                pmTr->translation = tr->position;
            }
        }
    }

};

REGISTER_SCRIPT(EnemyAI)
