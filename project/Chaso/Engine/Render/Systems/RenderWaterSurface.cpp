#include "RenderWaterSurface.h"
#include "RenderContext.h"
#include "RenderCommon.h"
#include "RenderFFTOcean.h"
#include "RenderInteractiveWater.h"
#include "Dx12/PipelineManager.h"
#include "Dx12/SRVManager/SRVManager.h"
#include "Dx12/Dx12Core.h"
#include "Common/Log/Log.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace Chaso {
namespace {

/// @brief WaterSurface.CS.hlsl の cbuffer SurfaceParams と同じ並び
struct SurfaceCB {
  float originX = 0.0f;    ///< テクセル (0, 0) の中心のワールド X
  float originZ = 0.0f;    ///< テクセル (0, 0) の中心のワールド Z
  float texelX = 1.0f;     ///< 1 テクセルのワールド幅 X（m）
  float texelZ = 1.0f;     ///< 1 テクセルのワールド幅 Z（m）
  uint32_t sizeX = kWaterSurfaceMapSize; ///< テクセル数 X
  uint32_t sizeZ = kWaterSurfaceMapSize; ///< テクセル数 Z
  uint32_t iterations = 3; ///< XZ 変位の逆解きの反復回数
  float pad = 0.0f;        ///< 未使用
};
static_assert(sizeof(SurfaceCB) == 32, "SurfaceCB layout must match WaterSurface.CS.hlsl");

constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R32_FLOAT; ///< 高さマップの形式（静水面からの高さ m）
constexpr int kN = kWaterSurfaceMapSize;               ///< 一辺のテクセル数

/// @brief 読み戻しのスロット数
/// @details 同じスロットへ再コピーするのは kReadbackCount フレーム後。CommandContext::BeginFrame が
///          (kMaxFrames) フレーム前の完了を待つので、kReadbackCount >= kMaxFrames（3）なら
///          GPU がまだコピー中のバッファを CPU が触ることはない（RenderInteractiveWater と同じ理屈）。
constexpr int kReadbackCount = 4;

/// @brief 高さマップが覆う範囲（ワールド）
struct Window {
  float originX = 0.0f; ///< テクセル (0, 0) の中心のワールド X
  float originZ = 0.0f; ///< テクセル (0, 0) の中心のワールド Z
  float texelX = 1.0f;  ///< 1 テクセルのワールド幅 X（m）
  float texelZ = 1.0f;  ///< 1 テクセルのワールド幅 Z（m）
};

/// @brief 読み戻しリングの 1 スロット
struct ReadbackSlot {
  Microsoft::WRL::ComPtr<ID3D12Resource> buffer; ///< READBACK ヒープのバッファ
  uint64_t fenceValue = 0; ///< このスロットへのコピーを含むコマンドが完了するフェンス値（0 = 未使用）
  Window window;           ///< コピーした高さマップの範囲
};

Microsoft::WRL::ComPtr<ID3D12Resource> s_heightMap; ///< 高さマップ（ずっと UAV のまま。コピーのときだけ COPY_SOURCE）
SRVManager::Handle s_uav;                           ///< 高さマップの UAV
Chaso::DynamicCB<SurfaceCB> s_cb;                      ///< 範囲の定数バッファ

ReadbackSlot s_readback[kReadbackCount];            ///< 読み戻しリング
int s_writeIdx = 0;                                 ///< このフレームにコピーを書き込むスロット
D3D12_PLACED_SUBRESOURCE_FOOTPRINT s_footprint{};   ///< 高さマップをバッファへコピーするときの配置
UINT64 s_totalBytes = 0;                            ///< 読み戻しバッファ 1 つのサイズ（バイト）

bool s_initialized = false;          ///< InitWaterSurface 済みか
uint64_t s_lastUpdateSerial = ~0ull; ///< 最後に BeginWaterSurfaceUpdate が true を返したフレームの通し番号
Window s_pendingWindow;              ///< このフレームに計算する範囲（記録時に CB へ写す）

std::vector<float> s_cpuHeight;      ///< 読み戻した高さ（kN*kN、行優先 z*kN+x）
Window s_cpuWindow;                  ///< s_cpuHeight の範囲
bool s_cpuHasData = false;           ///< s_cpuHeight に有効なデータがあるか
uint64_t s_cpuDataSerial = 0;        ///< s_cpuHeight を写したフレームの通し番号
uint64_t s_lastConsumedFence = 0;    ///< 最後に写したスロットのフェンス値

/// @brief 水面を描かなくなってからこのフレーム数を過ぎたら、読み戻したデータを使わない（平らな水面として扱う）
constexpr uint64_t kStaleFrames = 10;

/// @brief フェンスが通った中でいちばん新しいスロットを CPU 配列へ写す（GPU 待ちはしない）
void ConsumeReadback() {
  auto &ctx = GetRenderContext();
  if (!ctx.Ctx() || !ctx.Ctx()->core) return;
  const uint64_t completed = ctx.Ctx()->core->GetCompletedFenceValue();

  int best = -1;
  uint64_t bestFence = s_lastConsumedFence;
  for (int i = 0; i < kReadbackCount; ++i) {
    const uint64_t f = s_readback[i].fenceValue;
    if (f != 0 && f <= completed && f > bestFence) {
      best = i;
      bestFence = f;
    }
  }
  if (best < 0) return;

  const D3D12_RANGE readRange{0, static_cast<SIZE_T>(s_totalBytes)};
  void *mapped = nullptr;
  if (SUCCEEDED(s_readback[best].buffer->Map(0, &readRange, &mapped)) && mapped) {
    const UINT rowPitch = s_footprint.Footprint.RowPitch;
    const auto *src = static_cast<const uint8_t *>(mapped);
    for (int z = 0; z < kN; ++z) {
      std::memcpy(&s_cpuHeight[static_cast<size_t>(z) * kN], src + static_cast<size_t>(z) * rowPitch,
                  sizeof(float) * kN);
    }
    const D3D12_RANGE noWrite{0, 0};
    s_readback[best].buffer->Unmap(0, &noWrite);
    s_cpuWindow = s_readback[best].window;
    s_cpuHasData = true;
    s_cpuDataSerial = CurrentFrameSerial();
    s_lastConsumedFence = bestFence;
  }
  // 写したものとそれより古いスロットは捨てる（同じデータを二度読まない）
  for (auto &s : s_readback) {
    if (s.fenceValue != 0 && s.fenceValue <= bestFence) s.fenceValue = 0;
  }
}

/// @brief 読み戻したデータが今使えるか
/// @return 使えるなら true
bool HasFreshData() {
  return s_cpuHasData && CurrentFrameSerial() - s_cpuDataSerial <= kStaleFrames;
}

/// @brief 読み戻した高さマップを双線形で読む
/// @param x ワールド X
/// @param z ワールド Z
/// @return 静水面からの高さ（m）。範囲外は 0
float SampleCpu(float x, float z) {
  const float fx = (x - s_cpuWindow.originX) / s_cpuWindow.texelX;
  const float fz = (z - s_cpuWindow.originZ) / s_cpuWindow.texelZ;
  const float maxIdx = static_cast<float>(kN - 1);
  if (!(fx >= 0.0f && fz >= 0.0f && fx <= maxIdx && fz <= maxIdx)) return 0.0f; // 水面の外（NaN もここ）
  const int x0 = (std::min)(static_cast<int>(fx), kN - 2);
  const int z0 = (std::min)(static_cast<int>(fz), kN - 2);
  const float tx = fx - static_cast<float>(x0);
  const float tz = fz - static_cast<float>(z0);
  const float *m = s_cpuHeight.data();
  const float h00 = m[z0 * kN + x0];
  const float h10 = m[z0 * kN + x0 + 1];
  const float h01 = m[(z0 + 1) * kN + x0];
  const float h11 = m[(z0 + 1) * kN + x0 + 1];
  const float a = h00 + (h10 - h00) * tx;
  const float b = h01 + (h11 - h01) * tx;
  return a + (b - a) * tz;
}

} // namespace

void InitWaterSurface() {
  if (s_initialized) return;
  auto &ctx = GetRenderContext();
  if (!ctx.IsInitialized() || !ctx.Ctx() || !ctx.Ctx()->core) return;
  ID3D12Device *device = ctx.Device();

  // 高さマップ（UAV）
  D3D12_RESOURCE_DESC desc = {};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  desc.Width = kN;
  desc.Height = kN;
  desc.DepthOrArraySize = 1;
  desc.MipLevels = 1;
  desc.Format = kFormat;
  desc.SampleDesc.Count = 1;
  desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  D3D12_HEAP_PROPERTIES heap = {};
  heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                                             IID_PPV_ARGS(&s_heightMap)))) {
    Log::Print("[RenderWaterSurface] failed to create height map (water height readback disabled)");
    return;
  }
  s_heightMap->SetName(L"WaterSurface_HeightMap");

  // 読み戻しバッファ
  UINT numRows = 0;
  UINT64 rowSize = 0;
  device->GetCopyableFootprints(&desc, 0, 1, 0, &s_footprint, &numRows, &rowSize, &s_totalBytes);

  D3D12_HEAP_PROPERTIES rbHeap = {};
  rbHeap.Type = D3D12_HEAP_TYPE_READBACK;
  D3D12_RESOURCE_DESC rbDesc = {};
  rbDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  rbDesc.Width = s_totalBytes;
  rbDesc.Height = 1;
  rbDesc.DepthOrArraySize = 1;
  rbDesc.MipLevels = 1;
  rbDesc.Format = DXGI_FORMAT_UNKNOWN;
  rbDesc.SampleDesc.Count = 1;
  rbDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  for (int i = 0; i < kReadbackCount; ++i) {
    if (FAILED(device->CreateCommittedResource(&rbHeap, D3D12_HEAP_FLAG_NONE, &rbDesc,
                                               D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&s_readback[i].buffer)))) {
      Log::Print("[RenderWaterSurface] failed to create readback buffer (water height readback disabled)");
      for (auto &s : s_readback) s.buffer.Reset();
      s_heightMap.Reset();
      return;
    }
    s_readback[i].buffer->SetName(L"WaterSurface_Readback");
    s_readback[i].fenceValue = 0;
  }

  s_uav = ctx.Ctx()->core->SRVMan().CreateTexture2DUAV(s_heightMap.Get(), kFormat);
  s_cpuHeight.assign(static_cast<size_t>(kN) * kN, 0.0f);
  s_cpuHasData = false;
  s_lastConsumedFence = 0;
  s_lastUpdateSerial = ~0ull;
  s_initialized = true;
  Log::Print("[RenderWaterSurface] Initialized");
}

void TermWaterSurface() {
  if (!s_initialized) return;
  auto &ctx = GetRenderContext();
  if (ctx.Ctx() && ctx.Ctx()->core) {
    ctx.Ctx()->core->SRVMan().Free(s_uav);
  }
  s_uav = SRVManager::Handle{};
  for (auto &s : s_readback) {
    s.buffer.Reset();
    s.fenceValue = 0;
  }
  s_heightMap.Reset();
  s_cpuHeight.clear();
  s_cpuHasData = false;
  s_initialized = false;
  Log::Print("[RenderWaterSurface] Terminated");
}

bool BeginWaterSurfaceUpdate(float minX, float minZ, float sizeX, float sizeZ) {
  if (!s_initialized) return false;
  const uint64_t serial = CurrentFrameSerial();
  if (serial == s_lastUpdateSerial) return false; // 水面が何枚あっても 1 フレーム 1 回（CB も 1 つしか無い）
  s_lastUpdateSerial = serial;

  ConsumeReadback();

  const float step = 1.0f / static_cast<float>(kN - 1); // 両端のテクセルが範囲の縁に乗るように
  s_pendingWindow.originX = minX;
  s_pendingWindow.originZ = minZ;
  s_pendingWindow.texelX = (std::max)(sizeX, 0.01f) * step;
  s_pendingWindow.texelZ = (std::max)(sizeZ, 0.01f) * step;
  return true;
}

void RecordWaterSurface(ID3D12GraphicsCommandList *cl, D3D12_GPU_VIRTUAL_ADDRESS waterParams) {
  auto &rc = GetRenderContext();
  if (!s_initialized || !cl || waterParams == 0 || !rc.Ctx() || !rc.Ctx()->pipelineManager || !rc.Ctx()->core) {
    return;
  }
  auto *pm = rc.Ctx()->pipelineManager;
  ID3D12PipelineState *pso = pm->GetComputePSO("water_surface");
  ID3D12RootSignature *root = pm->GetComputeRoot("water_surface");
  if (!pso || !root) return;

  // t8: FFT の変位。FFT が無効なフレームはシェーダーが読まないが、テーブルを空にしないよう波紋のマップを仮に載せる
  D3D12_GPU_DESCRIPTOR_HANDLE fftSrv = GetFFTOceanDisplacementMap();
  if (fftSrv.ptr == 0) fftSrv = GetInteractiveWaterHeightMap();
  if (fftSrv.ptr == 0) return;

  const Window &w = s_pendingWindow;
  SurfaceCB &cb = s_cb.Value();
  cb.originX = w.originX;
  cb.originZ = w.originZ;
  cb.texelX = w.texelX;
  cb.texelZ = w.texelZ;

  cl->SetPipelineState(pso);
  cl->SetComputeRootSignature(root);
  cl->SetComputeRootConstantBufferView(0, s_cb.Address());
  cl->SetComputeRootConstantBufferView(1, waterParams);
  cl->SetComputeRootDescriptorTable(2, fftSrv);
  cl->SetComputeRootDescriptorTable(3, s_uav.gpu);
  cl->Dispatch(kN / 8, kN / 8, 1);

  // UAV → COPY_SOURCE → 読み戻しバッファへコピー → UAV
  D3D12_RESOURCE_BARRIER b = {};
  b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  b.Transition.pResource = s_heightMap.Get();
  b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
  b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
  b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
  cl->ResourceBarrier(1, &b);

  ReadbackSlot &slot = s_readback[s_writeIdx];
  D3D12_TEXTURE_COPY_LOCATION dst = {};
  dst.pResource = slot.buffer.Get();
  dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
  dst.PlacedFootprint = s_footprint;
  D3D12_TEXTURE_COPY_LOCATION src = {};
  src.pResource = s_heightMap.Get();
  src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
  src.SubresourceIndex = 0;
  cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

  std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
  cl->ResourceBarrier(1, &b);

  // このコマンドリストは EndFrame で実行され、その直後に「次のフェンス値」で Signal される
  slot.fenceValue = rc.Ctx()->core->GetNextFenceValue();
  slot.window = w;
  s_writeIdx = (s_writeIdx + 1) % kReadbackCount;
}

// ============================================================================
// 公開 API（RenderCommon.h）
// ============================================================================

float SampleWaterWaveHeight(float worldX, float worldZ) {
  if (!HasFreshData()) return 0.0f;
  return SampleCpu(worldX, worldZ);
}

Vector3 SampleWaterWaveNormal(float worldX, float worldZ) {
  if (!HasFreshData()) return {0.0f, 1.0f, 0.0f};
  // 1 テクセルずつ離れた 4 点の中心差分で傾きを取る
  const float dx = s_cpuWindow.texelX;
  const float dz = s_cpuWindow.texelZ;
  const float sx = (SampleCpu(worldX + dx, worldZ) - SampleCpu(worldX - dx, worldZ)) / (2.0f * dx);
  const float sz = (SampleCpu(worldX, worldZ + dz) - SampleCpu(worldX, worldZ - dz)) / (2.0f * dz);
  const float len = std::sqrt(sx * sx + 1.0f + sz * sz);
  return {-sx / len, 1.0f / len, -sz / len};
}

bool IsWaterSurfaceReady() { return HasFreshData(); }

} // namespace Chaso
