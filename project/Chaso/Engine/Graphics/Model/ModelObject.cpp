#include "ModelObject.h"
#include "Common/Log/Log.h"
#include "Render/FrameResource.h"
#include "Texture/TextureManager/TextureManager.h"
#include "imgui/imgui.h"
#include <algorithm>
#include <cassert>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace Chaso {
namespace fs = std::filesystem;

void ModelObject::Initialize(ID3D12Device *device) {
  resource_.Initialize(device);

  // 初期ライティングを反映
  ApplyLightingIfReady_();
}

void ModelObject::EnsureSphericalUVIfMissing() {
  if (resource_.GetMesh()) {
    resource_.GetMesh()->EnsureSphericalUVIfMissing();
  }
}

void ModelObject::SetColor(const Vector4 &color) {
  if (Material *mat = resource_.Mat()) {
    mat->color = color;
  }
}

void ModelObject::Update(const Matrix4x4 &view, const Matrix4x4 &proj) {
  cachedView_ = view;
  cachedProj_ = proj;
  hasVP_ = true;
}

const Matrix4x4 &ModelObject::CachedWorld() {
  auto sameMatrix = [](const Matrix4x4 &a, const Matrix4x4 &b) {
    for (int r = 0; r < 4; ++r)
      for (int c = 0; c < 4; ++c)
        if (a.m[r][c] != b.m[r][c]) return false;
    return true;
  };
  auto sameVec = [](const Vector3 &a, const Vector3 &b) {
    return a.x == b.x && a.y == b.y && a.z == b.z;
  };

  WorldCache &c = worldCache_;
  if (hasWorldOverride_) {
    if (c.valid && c.usedOverride && sameMatrix(c.overrideMatrix, worldOverride_)) {
      return c.world;
    }
    c.overrideMatrix = worldOverride_;
    c.world = worldOverride_;
    c.usedOverride = true;
  } else {
    if (c.valid && !c.usedOverride && sameVec(c.transform.scale, transform_.scale) &&
        sameVec(c.transform.rotation, transform_.rotation) &&
        sameVec(c.transform.translation, transform_.translation)) {
      return c.world;
    }
    c.transform = transform_;
    c.world = MakeAffineMatrix(transform_.scale, transform_.rotation, transform_.translation);
    c.usedOverride = false;
  }
  c.valid = true;
  c.witValid = false;
  return c.world;
}

const Matrix4x4 &ModelObject::CachedWorldInverseTranspose() {
  const Matrix4x4 &w = CachedWorld();
  if (!worldCache_.witValid) {
    worldCache_.worldInvTranspose = Transpose(Inverse(w));
    worldCache_.witValid = true;
  }
  return worldCache_.worldInvTranspose;
}

void ModelObject::Draw(ID3D12GraphicsCommandList *cmdList,
                       const Matrix4x4 &world, FrameResource &frame,
                       bool worldOnly) {
  if (!visible_)
    return;

  // View/Proj が無いなら単位行列で描く（事故防止）
  const Matrix4x4 view = hasVP_ ? cachedView_ : MakeIdentity4x4();
  const Matrix4x4 proj = hasVP_ ? cachedProj_ : MakeIdentity4x4();

  // スキニングモデルの場合
  if (HasSkinData()) {
    // CS スキニングが有効かつ Dispatch 済みの場合
    if (resource_.HasCSSkinning() && resource_.IsSkinningDispatched()) {
      // CS スキニング済み頂点で通常描画（object3d パイプラインで描画）
      resource_.DrawSkinnedCS(cmdList, world, view, proj, frame, worldOnly);
    } else if (!resource_.HasCSSkinning()) {
      // フォールバック: 従来の VS スキニング
      resource_.DrawSkinned(cmdList, world, view, proj, skinMatrices_, frame);
    }
    // CS 有効だが未 Dispatch → スキップ（次フレームで描画）
  } else {
    resource_.Draw(cmdList, world, view, proj, frame, worldOnly);
  }
}

void ModelObject::DrawBatch(ID3D12GraphicsCommandList *cmdList,
                            const Matrix4x4 &view, const Matrix4x4 &proj,
                            const std::vector<Transform> &instances,
                            FrameResource &frame, bool worldOnly) {
  resource_.DrawBatch(cmdList, view, proj, instances, frame, worldOnly);
}

void ModelObject::DrawBatch(ID3D12GraphicsCommandList *cmdList,
                            const Matrix4x4 &view, const Matrix4x4 &proj,
                            const std::vector<Transform> &instances,
                            const Chaso::Vector4 &color,
                            FrameResource &frame, bool worldOnly) {
  resource_.DrawBatch(cmdList, view, proj, instances, color, frame, worldOnly);
}

ModelObject &ModelObject::SetLightingConfig(LightingMode mode,
                                            const std::array<float, 3> &color,
                                            const std::array<float, 3> &dir,
                                            float intensity) {
  initialLighting_.mode = mode;
  initialLighting_.color[0] = color[0];
  initialLighting_.color[1] = color[1];
  initialLighting_.color[2] = color[2];

  initialLighting_.dir[0] = dir[0];
  initialLighting_.dir[1] = dir[1];
  initialLighting_.dir[2] = dir[2];

  initialLighting_.intensity = intensity;

  ApplyLightingIfReady_();
  return *this;
}

void ModelObject::ApplyLightingIfReady_() {
  resource_.ApplyLighting(static_cast<int>(initialLighting_.mode),
                          initialLighting_.color, initialLighting_.dir,
                          initialLighting_.intensity);

  // 環境マップ係数を再適用（Initialize後のリセット対策）
  if (Material *mat = resource_.Mat()) {
    mat->environmentCoefficient = initialEnvCoeff_;
  }
}

// ============================================================================
// アニメーション・スケルトン関連
// ============================================================================

// ------------------------------------------------------------------
// CreateJoint: Node から Joint を再帰的に作成する
// ------------------------------------------------------------------
// 深さ優先探索で、必ず親の Index が自身より若くなるように Joints に登録する。
// これにより、配列先頭から順に Update すれば階層計算が正しく行える。
/// @brief Node から Joint を再帰的に作成して joints に追加する
/// @param node   変換元のノード
/// @param parent 親 Joint の Index（ルートなら無し）
/// @param joints 追加先の Joint 配列
/// @return 作成した Joint の Index
static int32_t CreateJoint(const Node& node,
                           const std::optional<int32_t>& parent,
                           std::vector<Joint>& joints) {
    Joint joint;
    joint.name = node.name;
    joint.localMatrix = node.localMatrix;
    joint.skeletonSpaceMatrix = MakeIdentity4x4();
    joint.transform = node.transform;
    joint.index = int32_t(joints.size()); // 現在登録されている数を Index に
    joint.parent = parent;

    // まず自分を Joint 列に追加（子より先に追加することで Index 順を保証）
    joints.push_back(joint);

    // 子 Node に対して再帰
    for (const Node& child : node.children) {
        // 子 Joint を作成し、その Index を取得
        int32_t childIndex = CreateJoint(child, joint.index, joints);
        // 自分（既に push 済み）の children 配列に childIndex を追加
        joints[joint.index].children.push_back(childIndex);
    }

    // 自身の Index を返す
    return joint.index;
}

// ------------------------------------------------------------------
// CreateSkeleton: Node 階層から Skeleton を構築する
// ------------------------------------------------------------------
/// @brief Node 階層から Skeleton を構築する
/// @param rootNode ルートノード
/// @return 構築した Skeleton（jointMap も作成済み）
static Skeleton CreateSkeleton(const Node& rootNode) {
    Skeleton skeleton;

    // RootNode から Joint 配列を構築（深さ優先探索）
    skeleton.root = CreateJoint(rootNode, {}, skeleton.joints);

    // 名前と Index のマッピングを行い、アクセスしやすくする
    for (const Joint& joint : skeleton.joints) {
        skeleton.jointMap.emplace(joint.name, joint.index);
    }

    return skeleton;
}

// ------------------------------------------------------------------
// UpdateSkeleton: 全 Joint の localMatrix と skeletonSpaceMatrix を更新
// ------------------------------------------------------------------
// joints は親が必ず先（若い Index）に入っているため、先頭から順に処理すれば
// 親の skeletonSpaceMatrix は必ず計算済み。
/// @brief 全 Joint の localMatrix と skeletonSpaceMatrix を更新する
/// @param skeleton 更新対象のスケルトン
static void UpdateSkeleton(Skeleton& skeleton) {
    for (Joint& joint : skeleton.joints) {
        // Transform から localMatrix を再構築
        joint.localMatrix = MakeAffineMatrix(
            joint.transform.scale,
            joint.transform.rotate,
            joint.transform.translate);

        // skeletonSpaceMatrix の計算
        if (joint.parent) {
            // 親がいれば親の行列を掛ける
            joint.skeletonSpaceMatrix = Multiply(
                joint.localMatrix,
                skeleton.joints[*joint.parent].skeletonSpaceMatrix);
        } else {
            // 親がいないので localMatrix と skeletonSpaceMatrix は一致する
            joint.skeletonSpaceMatrix = joint.localMatrix;
        }
    }
}

// ------------------------------------------------------------------
// ルートモーション除去
// ------------------------------------------------------------------
// Walk / Run などのアニメーションには、キーフレーム自体に前進移動
// （ルートモーション）が焼き込まれている場合がある。スクリプト側で
// TransformComponent を動かして移動させる設計では、これが二重適用となり
//   ・メッシュだけがコライダー（Transform 位置）より前に進んでいく
//   ・アニメーションがループした瞬間に Transform 位置までワープして戻る
// という不具合になる。
//
// ここでは「最終キー − 先頭キー」＝ 1 ループでの純移動量を、経過時間に対して
// 線形に差し引くことでドリフト成分のみを打ち消す。この方式には次の利点がある。
//   ・純移動量が 0 のアニメーション（Idle / Attack 等）は一切影響を受けない
//   ・上下の揺れや溜めなどのオシレーションはそのまま残る
//   ・t=0 と t=duration で補正量が首尾一致するため、ループの継ぎ目が跳ねない
// なお、GLB を再エクスポートする必要はない（読み込み後の実行時補正）。

static constexpr float kRootMotionDriftThreshold = 0.02f; ///< これ以下の純移動量は誤差として無視する
static constexpr int32_t kRootMotionMaxDepth = 4;         ///< ルート系と見なす階層の深さ上限

/// @brief Joint のスケルトンルートからの階層の深さを求める
/// @param skeleton スケルトン
/// @param joint    対象の Joint
/// @return 深さ（ルートが 0。kRootMotionMaxDepth を超えた時点で打ち切る）
static int32_t GetJointDepth(const Skeleton& skeleton, const Joint& joint) {
    int32_t depth = 0;
    std::optional<int32_t> parent = joint.parent;
    while (parent && depth <= kRootMotionMaxDepth) {
        ++depth;
        parent = skeleton.joints[*parent].parent;
    }
    return depth;
}

/// @brief 指定 Animation でルートモーションを担っている Joint 名を探す
/// @param skeleton  スケルトン
/// @param animation 対象のアニメーション
/// @return 該当 Joint 名。ルートモーションが無ければ空文字列
/// @details joints は必ず親が先に並んでいるため、先頭から走査して最初に
///          条件を満たしたものが階層最上位のルートモーション Joint となる。
///          手足のボーンを誤って対象にしないよう、階層の深さで絞り込む。
static std::string FindRootMotionJointName(const Skeleton& skeleton,
                                           const Chaso::Animation& animation) {
    for (const Joint& joint : skeleton.joints) {
        if (GetJointDepth(skeleton, joint) > kRootMotionMaxDepth) continue;

        auto it = animation.nodeAnimations.find(joint.name);
        if (it == animation.nodeAnimations.end()) continue;

        const std::vector<Chaso::KeyframeVector3>& keys = it->second.translate;
        if (keys.size() < 2) continue;

        const Chaso::Vector3& head = keys.front().value;
        const Chaso::Vector3& tail = keys.back().value;
        if (std::abs(tail.x - head.x) > kRootMotionDriftThreshold ||
            std::abs(tail.y - head.y) > kRootMotionDriftThreshold ||
            std::abs(tail.z - head.z) > kRootMotionDriftThreshold) {
            return joint.name;
        }
    }
    return std::string();
}

/// @brief ルートモーション分の移動を打ち消した translation を返す
/// @param nodeAnim      対象 Joint の NodeAnimation
/// @param time          現在の再生時刻（秒）
/// @param raw           補正前の補間済み translation
/// @param restTranslate バインドポーズ（rest）での translation。nullptr なら開始オフセット補正を行わない
/// @return 補正後の translation（キーが 2 つ未満・尺が 0 なら raw のまま）
/// @details 打ち消す成分は 2 つある。
///          (1) クリップ内で進んだ分（線形ドリフト）: 先頭 → 末尾の差分を経過割合で按分して引く。
///          (2) クリップ先頭そのものが rest からズレている分（開始オフセット）:
///              例えば farmer.glb の走りモーションは Hip が既に約 0.5m 前進した位置から
///              始まっているため、(1) だけではモデル全体が常に約 0.5m 前へズレたまま再生される。
///              その状態では当たり判定（Transform 位置）より前にモデルが描画され、
///              壁の手前で止まってもモデルだけが壁にめり込んで見える。
static Chaso::Vector3 RemoveRootMotionDrift(const Chaso::NodeAnimation& nodeAnim,
                                         float time,
                                         const Chaso::Vector3& raw,
                                         const Chaso::Vector3* restTranslate) {
    const std::vector<Chaso::KeyframeVector3>& keys = nodeAnim.translate;
    if (keys.size() < 2) return raw;

    const float startTime = keys.front().time;
    const float endTime = keys.back().time;
    const float span = endTime - startTime;
    if (span <= 1e-6f) return raw;

    // 経過割合（0.0〜1.0）にクランプ
    float ratio = (time - startTime) / span;
    if (ratio < 0.0f) ratio = 0.0f;
    if (ratio > 1.0f) ratio = 1.0f;

    const Chaso::Vector3& head = keys.front().value;
    const Chaso::Vector3& tail = keys.back().value;
    Chaso::Vector3 result{
        raw.x - (tail.x - head.x) * ratio,
        raw.y - (tail.y - head.y) * ratio,
        raw.z - (tail.z - head.z) * ratio
    };

    // (2) 開始オフセットの補正：クリップ先頭を rest の位置に揃える
    if (restTranslate) {
        result.x -= (head.x - restTranslate->x);
        result.y -= (head.y - restTranslate->y);
        result.z -= (head.z - restTranslate->z);
    }
    return result;
}

/// @brief rest translation を引く
/// @param restTranslations Joint 名 → rest translation の表（nullptr 可）
/// @param jointName        対象の Joint 名
/// @return rest translation へのポインタ（無ければ nullptr）
static const Chaso::Vector3* FindRestTranslate(
    const std::map<std::string, Chaso::Vector3>* restTranslations,
    const std::string& jointName) {
    if (!restTranslations) return nullptr;
    auto it = restTranslations->find(jointName);
    return (it != restTranslations->end()) ? &it->second : nullptr;
}

// ------------------------------------------------------------------
// CaptureRestPose_: バインドポーズの translation を控える
// ------------------------------------------------------------------
// ApplyAnimation は joint.transform を毎フレーム上書きしてしまうため、
// CreateSkeleton 直後（＝まだ rest 値が入っている状態）で控えておく必要がある。
void ModelObject::CaptureRestPose_() {
    restTranslations_.clear();
    for (const Joint& joint : skeleton_.joints) {
        restTranslations_[joint.name] = joint.transform.translate;
    }
}

// ------------------------------------------------------------------
// ResolveRootMotionJoint_: ルートモーション担当 Joint の遅延判定
// ------------------------------------------------------------------
void ModelObject::ResolveRootMotionJoint_() {
    if (rootMotionResolved_) return;
    if (!hasSkeleton_) return; // スケルトン構築後にのみ判定できる

    // 対象はスキン付きモデル（キャラクター）のみに限定する。
    // AnimatedCube のような単一ノードアニメーションのプロップは、
    // 移動そのものがアニメーションの意図なので触ってはいけない。
    const auto mesh = resource_.GetMesh();
    const bool skinned = (mesh && mesh->HasSkinData());

    rootMotionJointName_ = (removeRootMotion_ && skinned)
        ? FindRootMotionJointName(skeleton_, animation_)
        : std::string();
    rootMotionResolved_ = true;
}

// ------------------------------------------------------------------
// ApplyAnimation: Skeleton に Animation を適用する
// ------------------------------------------------------------------
// 全 Joint をループし、対象の Joint に NodeAnimation があれば
// キーフレーム補間して transform に書き込む。
// rootMotionJoint に一致する Joint は、焼き込まれた移動量を差し引いて適用する。
/// @brief Skeleton の各 Joint の transform に Animation の値を書き込む
/// @param skeleton         適用先のスケルトン
/// @param animation        適用するアニメーション
/// @param animationTime    再生時刻（秒）
/// @param rootMotionJoint  ルートモーションを除去する Joint 名（空なら除去しない）
/// @param restTranslations Joint 名 → rest translation の表（nullptr 可）
static void ApplyAnimation(Skeleton& skeleton,
                           const Chaso::Animation& animation,
                           float animationTime,
                           const std::string& rootMotionJoint,
                           const std::map<std::string, Chaso::Vector3>* restTranslations) {
    for (Joint& joint : skeleton.joints) {
        // 対象の Joint の Animation があれば、値の適用を行う
        // C++17 の初期化付き if 文
        if (auto it = animation.nodeAnimations.find(joint.name);
            it != animation.nodeAnimations.end()) {
            const Chaso::NodeAnimation& nodeAnim = it->second;

            Chaso::Vector3 translate =
                Chaso::CalculateValue(nodeAnim.translate, animationTime);
            if (!rootMotionJoint.empty() && joint.name == rootMotionJoint) {
                translate = RemoveRootMotionDrift(nodeAnim, animationTime, translate,
                                                  FindRestTranslate(restTranslations, joint.name));
            }

            joint.transform.translate = translate;
            joint.transform.rotate =
                Chaso::CalculateValue(nodeAnim.rotate, animationTime);
            joint.transform.scale =
                Chaso::CalculateValue(nodeAnim.scale, animationTime);
        }
    }
}

// ------------------------------------------------------------------
// ApplyAnimationBlend: 2 つの Animation を同時に進めて t でブレンド適用する（回転は球面線形補間）
// ------------------------------------------------------------------
/// @brief 2 つの Animation をブレンドして Skeleton に書き込む
/// @param skeleton         適用先のスケルトン
/// @param animA            切り替え前のアニメーション（A）
/// @param timeA            A の再生時刻（秒）
/// @param animB            切り替え後のアニメーション（B）
/// @param timeB            B の再生時刻（秒）
/// @param t                ブレンド割合（0 = A のみ, 1 = B のみ）
/// @param rootMotionJointA A でルートモーションを除去する Joint 名（空なら除去しない）
/// @param rootMotionJointB B でルートモーションを除去する Joint 名（空なら除去しない）
/// @param restTranslations Joint 名 → rest translation の表（nullptr 可）
/// @note 片方にしかキーが無い Joint は、そちらの値をそのまま使う。
static void ApplyAnimationBlend(Skeleton& skeleton,
                                const Chaso::Animation& animA, float timeA,
                                const Chaso::Animation& animB, float timeB,
                                float t,
                                const std::string& rootMotionJointA,
                                const std::string& rootMotionJointB,
                                const std::map<std::string, Chaso::Vector3>* restTranslations) {
    for (Joint& joint : skeleton.joints) {
        auto itA = animA.nodeAnimations.find(joint.name);
        auto itB = animB.nodeAnimations.find(joint.name);

        bool hasA = (itA != animA.nodeAnimations.end());
        bool hasB = (itB != animB.nodeAnimations.end());

        // ルートモーション除去の対象 Joint か（A / B で別々に判定する）
        const bool isRootA = (!rootMotionJointA.empty() && joint.name == rootMotionJointA);
        const bool isRootB = (!rootMotionJointB.empty() && joint.name == rootMotionJointB);
        const Chaso::Vector3* rest = FindRestTranslate(restTranslations, joint.name);

        if (hasA && hasB) {
            const Chaso::NodeAnimation& nodeAnimA = itA->second;
            const Chaso::NodeAnimation& nodeAnimB = itB->second;

            Chaso::Vector3 posA = Chaso::CalculateValue(nodeAnimA.translate, timeA);
            Chaso::Vector3 posB = Chaso::CalculateValue(nodeAnimB.translate, timeB);
            if (isRootA) posA = RemoveRootMotionDrift(nodeAnimA, timeA, posA, rest);
            if (isRootB) posB = RemoveRootMotionDrift(nodeAnimB, timeB, posB, rest);
            Chaso::Quaternion rotA = Chaso::CalculateValue(nodeAnimA.rotate, timeA);
            Chaso::Quaternion rotB = Chaso::CalculateValue(nodeAnimB.rotate, timeB);
            Chaso::Vector3 sclA = Chaso::CalculateValue(nodeAnimA.scale, timeA);
            Chaso::Vector3 sclB = Chaso::CalculateValue(nodeAnimB.scale, timeB);

            // 補間: tB + (1-t)A （回転は Slerp）
            joint.transform.translate = Lerp(posA, posB, t);
            joint.transform.rotate    = Slerp(rotA, rotB, t);
            joint.transform.scale     = Lerp(sclA, sclB, t);
        } else if (hasB) {
            // 次のアニメーションにしかキーが無い場合はBのみ適用
            const Chaso::NodeAnimation& nodeAnimB = itB->second;
            Chaso::Vector3 posB = Chaso::CalculateValue(nodeAnimB.translate, timeB);
            if (isRootB) posB = RemoveRootMotionDrift(nodeAnimB, timeB, posB, rest);
            joint.transform.translate = posB;
            joint.transform.rotate    = Chaso::CalculateValue(nodeAnimB.rotate, timeB);
            joint.transform.scale     = Chaso::CalculateValue(nodeAnimB.scale, timeB);
        } else if (hasA) {
            // 前のアニメーションにしかキーが無い場合はAのみ適用
            const Chaso::NodeAnimation& nodeAnimA = itA->second;
            Chaso::Vector3 posA = Chaso::CalculateValue(nodeAnimA.translate, timeA);
            if (isRootA) posA = RemoveRootMotionDrift(nodeAnimA, timeA, posA, rest);
            joint.transform.translate = posA;
            joint.transform.rotate    = Chaso::CalculateValue(nodeAnimA.rotate, timeA);
            joint.transform.scale     = Chaso::CalculateValue(nodeAnimA.scale, timeA);
        }
    }
}

// ------------------------------------------------------------------
// AttachAnimation: アニメーションの読み込みとスケルトン構築
// ------------------------------------------------------------------

void ModelObject::AttachAnimation() {
    // filePath_ がディレクトリの場合、ModelMesh が解決した実ファイルパスを使う
    std::string animPath = filePath_;
    if (resource_.GetMesh() && !resource_.GetMesh()->SourceFilePath().empty()) {
        animPath = resource_.GetMesh()->SourceFilePath();
    }
    AttachAnimation(animPath);
}

void ModelObject::AttachAnimation(const std::string& filePath) {
    AttachAnimation(filePath, 0);
}

void ModelObject::AttachAnimation(const std::string& filePath, int animIndex) {
    if (filePath.empty()) return;
    animationRequested_ = true;
    animation_ = Chaso::LoadAnimationFile(filePath, animIndex);
    isAnimated_ = (animation_.duration > 0.0f && !animation_.nodeAnimations.empty());
    animationTime_ = 0.0f;
    blendFactor_ = 1.0f; // 新しくアタッチされたらブレンドなし

    // ルートモーション担当 Joint はアニメーションごとに異なるため再判定させる
    rootMotionResolved_ = false;
    rootMotionJointName_.clear();
    prevRootMotionJointName_.clear();

    // メッシュが既にロード済みなら Skeleton を即座に構築
    if (resource_.GetMesh() && resource_.GetMesh()->Ready()) {
        skeleton_ = CreateSkeleton(resource_.GetMesh()->RootNode());
        CaptureRestPose_(); // アニメーション適用前に rest を控える
        UpdateSkeleton(skeleton_);
        hasSkeleton_ = true;
    }
    // メッシュ未ロードの場合、UpdateAnimation 内で遅延構築する
}

// ------------------------------------------------------------------
// CrossfadeAnimation: 前の Animation とブレンド切り替え
// ------------------------------------------------------------------
void ModelObject::CrossfadeAnimation(const std::string& filePath, float blendDuration) {
    CrossfadeAnimation(filePath, 0, blendDuration);
}

void ModelObject::CrossfadeAnimation(const std::string& filePath, int animIndex, float blendDuration) {
    if (filePath.empty()) return;

    // まだアニメーションが未再生、またはブレンド秒数がほぼ 0 の場合は通常アタッチ
    if (!isAnimated_ || blendDuration <= 0.001f) {
        AttachAnimation(filePath, animIndex);
        return;
    }

    // 現在の Animation（A）を退避
    prevAnimation_ = animation_;
    prevAnimationTime_ = animationTime_;
    blendDuration_ = blendDuration;
    blendFactor_ = 0.0f; // 補間割合 0.0（= 前アニメーション A から開始）
    animationRequested_ = true;

    // 現在のルートモーション担当 Joint（A）を退避してから再判定させる。
    // Attach 直後（UpdateAnimation を 1 度も通らずに）Crossfade された場合は
    // A 側が未判定のままなので、ここで先に解決しておく。これを省くと
    // ブレンド中だけ A の焼き込み移動が復活し、一瞬ドリフトして見える。
    ResolveRootMotionJoint_();
    prevRootMotionJointName_ = rootMotionJointName_;
    rootMotionJointName_.clear();
    rootMotionResolved_ = false;

    // 次の Animation（B）をロード
    animation_ = Chaso::LoadAnimationFile(filePath, animIndex);
    animationTime_ = 0.0f;
    isAnimated_ = (animation_.duration > 0.0f && !animation_.nodeAnimations.empty());

    if (!isAnimated_) {
        // 読み込み失敗時は補間をスキップして終了（退避した状態も破棄する）
        blendFactor_ = 1.0f;
        prevRootMotionJointName_.clear();
        return;
    }

    // メッシュが既にロード済みでスケルトン未作成なら構築
    if (resource_.GetMesh() && resource_.GetMesh()->Ready() && !hasSkeleton_) {
        skeleton_ = CreateSkeleton(resource_.GetMesh()->RootNode());
        CaptureRestPose_(); // アニメーション適用前に rest を控える
        UpdateSkeleton(skeleton_);
        hasSkeleton_ = true;
    }
}

// ------------------------------------------------------------------
// UpdateAnimation: 再生時間を進めてスケルトンとスキニング行列を更新
// ------------------------------------------------------------------

void ModelObject::UpdateAnimation(float dt) {
    if (!animationRequested_) return;

    // メッシュがまだロードされていない場合はスキップ
    if (!resource_.GetMesh() || !resource_.GetMesh()->Ready()) return;

    // アニメーションが未ロードの場合、メッシュの実ファイルパスでリトライ
    if (!isAnimated_) {
        const std::string& meshPath = resource_.GetMesh()->SourceFilePath();
        if (!meshPath.empty()) {
            animation_ = Chaso::LoadAnimationFile(meshPath);
            isAnimated_ = (animation_.duration > 0.0f && !animation_.nodeAnimations.empty());
        }
        if (!isAnimated_) {
            animationRequested_ = false; // リトライ失敗、以降は試みない
            return;
        }
    }

    // 遅延 Skeleton 構築（メッシュの非同期ロード完了を待つ）
    if (!hasSkeleton_) {
        skeleton_ = CreateSkeleton(resource_.GetMesh()->RootNode());
        CaptureRestPose_(); // アニメーション適用前に rest を控える
        UpdateSkeleton(skeleton_);
        hasSkeleton_ = true;
    }

    // ルートモーション担当 Joint の判定（アニメーション or スケルトン更新後に一度だけ）
    ResolveRootMotionJoint_();

    // 切り替え補間中の場合：前のアニメーション（A）も「同時に再生しておく」
    if (blendFactor_ < 1.0f) {
        prevAnimationTime_ += dt;
        if (prevAnimation_.duration > 1e-6f) {
            prevAnimationTime_ = std::fmod(prevAnimationTime_, prevAnimation_.duration);
        } else {
            prevAnimationTime_ = 0.0f;
        }

        // 補間割合 t を進行
        blendFactor_ += dt / blendDuration_;
        if (blendFactor_ >= 1.0f) {
            blendFactor_ = 1.0f;
            prevAnimation_ = Chaso::Animation(); // 切り替え完了、前のデータ解放
            prevRootMotionJointName_.clear();
        }
    }

    // 次のアニメーション（B）の時間を進める
    animationTime_ += dt;
    if (animation_.duration > 1e-6f) {
        animationTime_ = std::fmod(animationTime_, animation_.duration);
    } else {
        animationTime_ = 0.0f;
    }

    // Skeleton パス: 全 Joint の階層行列を更新
    if (hasSkeleton_) {
        if (blendFactor_ < 1.0f && !prevAnimation_.nodeAnimations.empty()) {
            // 2 つの Animation を同時に再生＆ tB + (1-t)A ブレンド（回転は Slerp）
            ApplyAnimationBlend(skeleton_, prevAnimation_, prevAnimationTime_, animation_, animationTime_, blendFactor_,
                                prevRootMotionJointName_, rootMotionJointName_, &restTranslations_);
        } else {
            // 単一アニメーションの適用
            ApplyAnimation(skeleton_, animation_, animationTime_, rootMotionJointName_, &restTranslations_);
        }
        // スクリプトからの Joint 姿勢の上書き（アニメーションより優先）
        for (const auto &[jointName, local] : jointOverrides_) {
            if (auto jit = skeleton_.jointMap.find(jointName); jit != skeleton_.jointMap.end()) {
                skeleton_.joints[jit->second].transform = local;
            }
        }
        UpdateSkeleton(skeleton_);

        // スキニング行列パレット計算: T_i = InverseBindPose_i * SkeletonSpaceMatrix_i
        const auto mesh = resource_.GetMesh();
        if (mesh && mesh->HasSkinData()) {
            const auto &skinData = mesh->GetSkinData();
            const auto &ibpMatrices = skinData.inverseBindPoseMatrices;
            skinMatrices_.resize(ibpMatrices.size());

            for (const auto &[jointName, boneIdx] : skinData.jointNameToIndex) {
                // jointMap を使って検索する
                auto jit = skeleton_.jointMap.find(jointName);
                if (jit != skeleton_.jointMap.end()) {
                    // T_i = IBP_i * SSM_i
                    skinMatrices_[boneIdx] = Multiply(
                        ibpMatrices[boneIdx],
                        skeleton_.joints[jit->second].skeletonSpaceMatrix);
                } else {
                    // ボーン名が Skeleton に無い場合は単位行列
                    skinMatrices_[boneIdx] = MakeIdentity4x4();
                }
            }
        }
    }

    // レガシーパス: アニメーションチャンネルが 1 つだけの場合
    // （AnimatedCube 等の単純アニメーション）は transform_ に適用する。
    if (!hasSkeleton_ && !HasSkinData() && animation_.nodeAnimations.size() == 1) {
        auto it = animation_.nodeAnimations.begin();
        Chaso::NodeAnimation& rootNodeAnim = it->second;
        if (blendFactor_ < 1.0f && prevAnimation_.nodeAnimations.size() == 1) {
            auto prevIt = prevAnimation_.nodeAnimations.begin();
            Chaso::Vector3 posA = Chaso::CalculateValue(prevIt->second.translate, prevAnimationTime_);
            Chaso::Vector3 posB = Chaso::CalculateValue(rootNodeAnim.translate, animationTime_);
            Chaso::Quaternion rotA = Chaso::CalculateValue(prevIt->second.rotate, prevAnimationTime_);
            Chaso::Quaternion rotB = Chaso::CalculateValue(rootNodeAnim.rotate, animationTime_);
            Chaso::Vector3 sclA = Chaso::CalculateValue(prevIt->second.scale, prevAnimationTime_);
            Chaso::Vector3 sclB = Chaso::CalculateValue(rootNodeAnim.scale, animationTime_);

            transform_.translation = Lerp(posA, posB, blendFactor_);
            transform_.rotation = QuaternionToEuler(Slerp(rotA, rotB, blendFactor_));
            transform_.scale = Lerp(sclA, sclB, blendFactor_);
        } else {
            transform_.translation = Chaso::CalculateValue(rootNodeAnim.translate, animationTime_);
            transform_.rotation = QuaternionToEuler(Chaso::CalculateValue(rootNodeAnim.rotate, animationTime_));
            transform_.scale = Chaso::CalculateValue(rootNodeAnim.scale, animationTime_);
        }
    }
}

// ------------------------------------------------------------------
// DrawSkeleton: デバッグ描画
// ------------------------------------------------------------------
// 各 Joint の skeletonSpaceMatrix × worldMatrix でワールド座標を算出し、
// Joint を球で、親子間を線で描画する。

// RenderCommon.h の RC 名前空間関数を使う前方宣言
void DrawLine3D(const Vector3& a, const Vector3& b, const Vector4& color,
                bool depth);
void DrawSphereRings3D(const Vector3& center, float radius,
                       const Vector4& color, int segments,
                       bool depth);

void ModelObject::DrawSkeleton() {
    if (!hasSkeleton_ || skeleton_.joints.empty()) return;

    // モデルの描画に使われているワールド行列を求める。
    // SetWorldOverride 中（ボーン追従など）に Transform の TRS から作ると、
    // モデル本体と骨格の位置がずれてしまう。
    const Chaso::Matrix4x4 world = hasWorldOverride_
        ? worldOverride_
        : MakeAffineMatrix(transform_.scale, transform_.rotation,
                           transform_.translation);

    // 各 Joint のワールド座標を先に求めておく（親の行列を二重計算しない）
    const size_t jointCount = skeleton_.joints.size();
    std::vector<Chaso::Vector3> jointPositions(jointCount);
    Chaso::Vector3 mn{FLT_MAX, FLT_MAX, FLT_MAX};
    Chaso::Vector3 mx{-FLT_MAX, -FLT_MAX, -FLT_MAX};

    for (size_t i = 0; i < jointCount; ++i) {
        // jointWorldMatrix = skeletonSpaceMatrix * worldMatrix
        const Chaso::Matrix4x4 jointWorld =
            Multiply(skeleton_.joints[i].skeletonSpaceMatrix, world);

        // 行列の平行移動成分からワールド座標を取得
        const Chaso::Vector3 pos = {jointWorld.m[3][0], jointWorld.m[3][1],
                                 jointWorld.m[3][2]};
        jointPositions[i] = pos;

        // windows.h が min / max を関数マクロとして定義しているため、
        // 括弧で囲んでマクロ展開を止める（このリポジトリでは NOMINMAX を定義していない）。
        mn.x = (std::min)(mn.x, pos.x); mx.x = (std::max)(mx.x, pos.x);
        mn.y = (std::min)(mn.y, pos.y); mx.y = (std::max)(mx.y, pos.y);
        mn.z = (std::min)(mn.z, pos.z); mx.z = (std::max)(mx.z, pos.z);
    }

    // 色定義
    const Chaso::Vector4 jointColor = {1.0f, 1.0f, 0.0f, 1.0f}; // 黄色（Joint 球）
    const Chaso::Vector4 boneColor  = {1.0f, 1.0f, 1.0f, 1.0f}; // 白（Bone 線）

    // Joint 球の半径は骨格の大きさから決める。
    // 固定値だとモデルのスケール（cm 単位のモデル等）によって
    // 点にしか見えない／巨大すぎるという状態になるため。
    const float extent = (std::max)({mx.x - mn.x, mx.y - mn.y, mx.z - mn.z});
    const float jointRadius = (extent > 1e-4f) ? extent * 0.015f : 0.02f;

    for (size_t i = 0; i < jointCount; ++i) {
        const Chaso::Vector3& jointPos = jointPositions[i];

        // Joint 位置に球を描画
        Chaso::DrawSphereRings3D(jointPos, jointRadius, jointColor, 8, false);

        // 親がいれば親 Joint との間に Bone 線を描画
        if (const auto& parent = skeleton_.joints[i].parent) {
            Chaso::DrawLine3D(jointPositions[*parent], jointPos, boneColor, false);
        }
    }
}

bool ModelObject::HasSkinData() const {
    const auto mesh = resource_.GetMesh();
    return mesh && mesh->HasSkinData() && !skinMatrices_.empty();
}

} // namespace Chaso
