#include "Skybox.h"
#include "../../Render/RenderContext.h"
#include "Common/SceneContext.h"
#include "../../Dx12/Dx12Core.h"
#include "../../Dx12/DeferredReleaseQueue/DeferredReleaseQueue.h"
#include "Math/Math.h"
#include "imgui/imgui.h"
#include <cassert>

namespace Chaso {
Skybox::~Skybox() {
  if (auto ctx = GetRenderContext().Ctx()) {
    auto& dq = ctx->core->DeferredRelease();
    (void)dq;
    // 今記録中のフレームを GPU が終えたら解放する（以前は UINT64_MAX で終了時まで保持していた）
    DeferredReleaseQueue::DeferRelease(std::move(vb_.resource));
    DeferredReleaseQueue::DeferRelease(std::move(ib_.resource));
  } else {
    vb_.resource.Reset();
    ib_.resource.Reset();
  }
}

void Skybox::Initialize(ID3D12Device *device) {
  device_ = device;

  // ボックスメッシュ生成
  BuildBox_();
  UploadVB_();
  UploadIB_();

  // 定数バッファ: WVP
  cbWvp_.dyn.Ptr()->WVP = MakeIdentity4x4();
  cbWvp_.dyn.Ptr()->World = MakeIdentity4x4();
  cbWvp_.dyn.Ptr()->worldInverseTranspose = MakeIdentity4x4();

  // 定数バッファ: マテリアル
  cbMat_.dyn.Ptr()->color = {1, 1, 1, 1};
  cbMat_.dyn.Ptr()->uvTransform = MakeIdentity4x4();
  cbMat_.dyn.Ptr()->lightingMode = 0; // ライティング無効

  // 定数バッファ: ライト（ダミー）
  cbLight_.dyn.Ptr()->color = {1, 1, 1, 1};
  cbLight_.dyn.Ptr()->direction = {0.0f, -1.0f, 0.0f};
  cbLight_.dyn.Ptr()->intensity = 0.0f; // Skybox はライティング不要
}

void Skybox::Update(const Matrix4x4 &view, const Matrix4x4 &proj) {
  Matrix4x4 world = MakeAffineMatrix(transform_.scale, transform_.rotation,
                                     transform_.translation);
  cbWvp_.dyn.Ptr()->World = world;
  cbWvp_.dyn.Ptr()->WVP = Multiply(world, Multiply(view, proj));
  cbWvp_.dyn.Ptr()->worldInverseTranspose = Transpose(Inverse(world));
}

void Skybox::Draw(ID3D12GraphicsCommandList *cmdList) {
  if (!vb_.resource || !ib_.resource || !visible_)
    return;

  cmdList->IASetVertexBuffers(0, 1, &vb_.view);
  cmdList->IASetIndexBuffer(&ib_.view);
  cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

  // ルートパラメータ: 0 = マテリアル、1 = WVP、2 = SRV、3 = ライト
  cmdList->SetGraphicsRootConstantBufferView(
      0, cbMat_.dyn.Address());
  cmdList->SetGraphicsRootConstantBufferView(
      1, cbWvp_.dyn.Address());
  cmdList->SetGraphicsRootDescriptorTable(2, textureSrv_);
  cmdList->SetGraphicsRootConstantBufferView(
      3, cbLight_.dyn.Address());

  cmdList->DrawIndexedInstanced(ib_.indexCount, 1, 0, 0, 0);
}

void Skybox::Draw(ID3D12GraphicsCommandList *cmdList, const Matrix4x4 &world) {
  if (!vb_.resource || !ib_.resource || !visible_ || !cbWvp_.dyn.Ptr())
    return;

  auto &ctx = GetRenderContext();
  cbWvp_.dyn.Ptr()->World = world;
  // View 行列の平行移動成分を落としてカメラ中心に固定する。
  // スカイボックスは「無限遠の背景」なので、カメラがステージを進んでも
  // 箱の外に出て背景が欠けることがないようにする（Skydome と同じ手法）。
  Matrix4x4 view = ctx.View();
  view.m[3][0] = 0.0f;
  view.m[3][1] = 0.0f;
  view.m[3][2] = 0.0f;
  Matrix4x4 vp = Multiply(view, ctx.Proj());
  cbWvp_.dyn.Ptr()->WVP = Multiply(world, vp);
  cbWvp_.dyn.Ptr()->worldInverseTranspose = Transpose(Inverse(world));

  Draw(cmdList);
}

void Skybox::BuildBox_() {
  vertices_.clear();
  indices_.clear();

  // 箱の 6 面（内側を向く）
  // 各面に 4 頂点、合計 24 頂点
  // position のみ重要（texcoord / normal はダミー）

  struct Face {
    Vector4 v[4]; // 4 頂点
  };

  // 内側を見るため、法線方向は内向き（インデックスで対応）
  Face faces[6] = {
      // 右面（+X）
      {{{1, 1, 1, 1}, {1, 1, -1, 1}, {1, -1, 1, 1}, {1, -1, -1, 1}}},
      // 左面（-X）
      {{{-1, 1, -1, 1}, {-1, 1, 1, 1}, {-1, -1, -1, 1}, {-1, -1, 1, 1}}},
      // 上面（+Y）
      {{{-1, 1, -1, 1}, {1, 1, -1, 1}, {-1, 1, 1, 1}, {1, 1, 1, 1}}},
      // 下面（-Y）
      {{{-1, -1, 1, 1}, {1, -1, 1, 1}, {-1, -1, -1, 1}, {1, -1, -1, 1}}},
      // 前面（+Z）
      {{{-1, 1, 1, 1}, {1, 1, 1, 1}, {-1, -1, 1, 1}, {1, -1, 1, 1}}},
      // 後面（-Z）
      {{{1, 1, -1, 1}, {-1, 1, -1, 1}, {1, -1, -1, 1}, {-1, -1, -1, 1}}},
  };

  for (int f = 0; f < 6; ++f) {
    uint16_t base = static_cast<uint16_t>(vertices_.size());

    for (int v = 0; v < 4; ++v) {
      VertexData vd{};
      vd.position = faces[f].v[v];
      vd.texcoord = {0.0f, 0.0f}; // Skybox では使わない
      vd.normal = {0.0f, 0.0f, 0.0f}; // Skybox では使わない
      vertices_.push_back(vd);
    }

    // 内側を向くインデックス（時計回り＝内側から見て反時計回り）
    // 三角形 1: 0, 1, 2
    // 三角形 2: 2, 1, 3
    indices_.push_back(base + 0);
    indices_.push_back(base + 1);
    indices_.push_back(base + 2);

    indices_.push_back(base + 2);
    indices_.push_back(base + 1);
    indices_.push_back(base + 3);
  }
}

void Skybox::UploadVB_() {
  vb_.vertexCount = static_cast<uint32_t>(vertices_.size());
  if (vb_.vertexCount == 0)
    return;

  const UINT sizeBytes = UINT(sizeof(VertexData) * vb_.vertexCount);
  vb_.resource =
      CreateBufferResource(device_.Get(), sizeBytes, L"Skybox::vb_");

  void *mapped = nullptr;
  vb_.resource->Map(0, nullptr, &mapped);
  std::memcpy(mapped, vertices_.data(), sizeBytes);
  vb_.resource->Unmap(0, nullptr);

  vb_.view.BufferLocation = vb_.resource->GetGPUVirtualAddress();
  vb_.view.SizeInBytes = sizeBytes;
  vb_.view.StrideInBytes = sizeof(VertexData);
}

void Skybox::UploadIB_() {
  ib_.indexCount = static_cast<uint32_t>(indices_.size());
  if (ib_.indexCount == 0)
    return;

  const UINT sizeBytes = UINT(sizeof(uint16_t) * ib_.indexCount);
  ib_.resource =
      CreateBufferResource(device_.Get(), sizeBytes, L"Skybox::ib_");
  assert(ib_.resource);

  uint16_t *mapped = nullptr;
  ib_.resource->Map(0, nullptr, reinterpret_cast<void **>(&mapped));
  std::memcpy(mapped, indices_.data(), sizeBytes);
  ib_.resource->Unmap(0, nullptr);

  ib_.view.BufferLocation = ib_.resource->GetGPUVirtualAddress();
  ib_.view.Format = DXGI_FORMAT_R16_UINT;
  ib_.view.SizeInBytes = sizeBytes;
}

} // namespace Chaso
