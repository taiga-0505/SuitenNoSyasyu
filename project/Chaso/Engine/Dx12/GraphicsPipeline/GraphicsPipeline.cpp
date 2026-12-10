#include "GraphicsPipeline.h"
#include "Common/Log/Log.h"
#include "DeferredReleaseQueue/DeferredReleaseQueue.h"
#include <memory>
#include <d3d12sdklayers.h>

namespace Chaso {
namespace {

/// @brief ルート引数を、ルートディスクリプタ（バッファを直接指す）にする
/// @param param          設定するルート引数
/// @param type           CBV / SRV / UAV
/// @param shaderRegister レジスタ番号（b# / t# / u#）
/// @param visibility     見えるシェーダステージ
void SetRootDescriptor(D3D12_ROOT_PARAMETER &param, D3D12_ROOT_PARAMETER_TYPE type,
                       UINT shaderRegister, D3D12_SHADER_VISIBILITY visibility) {
  param.ParameterType = type;
  param.ShaderVisibility = visibility;
  param.Descriptor.ShaderRegister = shaderRegister;
}

/// @brief ルート引数をルート CBV（b#）にする
/// @param param          設定するルート引数
/// @param shaderRegister レジスタ番号
/// @param visibility     見えるシェーダステージ
void SetRootCbv(D3D12_ROOT_PARAMETER &param, UINT shaderRegister, D3D12_SHADER_VISIBILITY visibility) {
  SetRootDescriptor(param, D3D12_ROOT_PARAMETER_TYPE_CBV, shaderRegister, visibility);
}

/// @brief ルート引数をルート SRV（t#、StructuredBuffer など）にする
/// @param param          設定するルート引数
/// @param shaderRegister レジスタ番号
/// @param visibility     見えるシェーダステージ
void SetRootSrv(D3D12_ROOT_PARAMETER &param, UINT shaderRegister, D3D12_SHADER_VISIBILITY visibility) {
  SetRootDescriptor(param, D3D12_ROOT_PARAMETER_TYPE_SRV, shaderRegister, visibility);
}

/// @brief ルート引数を、ディスクリプタ 1 個だけのテーブルにする
/// @param param          設定するルート引数
/// @param range          テーブルが指すレンジ（param より長生きする配列の要素を渡す）
/// @param rangeType      SRV / UAV / CBV
/// @param shaderRegister レジスタ番号
/// @param visibility     見えるシェーダステージ
void SetSingleTable(D3D12_ROOT_PARAMETER &param, D3D12_DESCRIPTOR_RANGE &range,
                    D3D12_DESCRIPTOR_RANGE_TYPE rangeType, UINT shaderRegister,
                    D3D12_SHADER_VISIBILITY visibility) {
  range.RangeType = rangeType;
  range.BaseShaderRegister = shaderRegister;
  range.NumDescriptors = 1;
  range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

  param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
  param.ShaderVisibility = visibility;
  param.DescriptorTable.NumDescriptorRanges = 1;
  param.DescriptorTable.pDescriptorRanges = &range;
}

/// @brief ルート引数を、SRV（t#）1 個のテーブルにする
/// @param param          設定するルート引数
/// @param range          テーブルが指すレンジ
/// @param shaderRegister レジスタ番号
/// @param visibility     見えるシェーダステージ
void SetSrvTable(D3D12_ROOT_PARAMETER &param, D3D12_DESCRIPTOR_RANGE &range, UINT shaderRegister,
                 D3D12_SHADER_VISIBILITY visibility) {
  SetSingleTable(param, range, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, shaderRegister, visibility);
}

/// @brief 静的サンプラーを作る
/// @param shaderRegister レジスタ番号（s#）
/// @param filter         フィルタ
/// @param address        U / V / W 共通のアドレスモード
/// @param visibility     見えるシェーダステージ
/// @param comparison     比較関数（比較サンプラーでなければ NEVER）
/// @param border         境界色
/// @return 設定済みの静的サンプラー
D3D12_STATIC_SAMPLER_DESC MakeStaticSampler(UINT shaderRegister, D3D12_FILTER filter,
                                            D3D12_TEXTURE_ADDRESS_MODE address,
                                            D3D12_SHADER_VISIBILITY visibility,
                                            D3D12_COMPARISON_FUNC comparison = D3D12_COMPARISON_FUNC_NEVER,
                                            D3D12_STATIC_BORDER_COLOR border = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK) {
  D3D12_STATIC_SAMPLER_DESC s{};
  s.Filter = filter;
  s.AddressU = s.AddressV = s.AddressW = address;
  s.ComparisonFunc = comparison;
  s.BorderColor = border;
  s.MaxLOD = D3D12_FLOAT32_MAX;
  s.ShaderRegister = shaderRegister;
  s.ShaderVisibility = visibility;
  return s;
}

} // namespace
void GraphicsPipeline::Term() {
  // ====================
  // リソース解放
  // ====================
  // PSO 解放
  pso_.Reset();
  // ルートシグネチャ解放
  root_.Reset();
  // デバイス参照をクリア
  device_.Reset();
}

void GraphicsPipeline::BuildEx(const D3D12_INPUT_ELEMENT_DESC *inputElems,
                               UINT elemCount, const D3D12_SHADER_BYTECODE &vs,
                               const D3D12_SHADER_BYTECODE &ps, DXGI_FORMAT rtvFmt,
                               DXGI_FORMAT dsvFmt,
                               const GPipelineOptions &opt,
                               const D3D12_CACHED_PIPELINE_STATE &cachedPSO) {
  // ====================
  // ルートシグネチャ
  // ====================
  // ルートシグネチャ構築
  BuildRootSignature_(opt.rootType);

  // ====================
  // パイプラインステート
  // ====================
  // PSO 作成
  D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
  d.pRootSignature = root_.Get();
  d.VS = vs.BytecodeLength > 0 ? vs : D3D12_SHADER_BYTECODE{nullptr, 0};
  d.PS = ps.BytecodeLength > 0 ? ps : D3D12_SHADER_BYTECODE{nullptr, 0};

  // 入力レイアウト
  D3D12_INPUT_LAYOUT_DESC ild{};
  ild.pInputElementDescs = inputElems;
  ild.NumElements = elemCount;
  d.InputLayout = ild;

  // ラスタライザ
  D3D12_RASTERIZER_DESC rs{};
  rs.FillMode = opt.fill;
  rs.CullMode = opt.cull;
  rs.FrontCounterClockwise = FALSE;
  rs.DepthBias = D3D12_DEFAULT_DEPTH_BIAS;
  rs.DepthBiasClamp = D3D12_DEFAULT_DEPTH_BIAS_CLAMP;
  rs.SlopeScaledDepthBias = D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS;
  rs.DepthClipEnable = TRUE;
  rs.MultisampleEnable = FALSE;
  rs.AntialiasedLineEnable = FALSE;
  d.RasterizerState = rs;

  // ブレンド
  D3D12_BLEND_DESC b{};
  b.AlphaToCoverageEnable = FALSE;
  b.IndependentBlendEnable = FALSE;
  auto &rt = b.RenderTarget[0];
  rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;

  BlendMode m = opt.blendMode;
  if (opt.enableAlphaBlend && m == kBlendModeNone)
    m = kBlendModeNormal;

  // ブレンドモードごとの設定表（BlendMode の並びと同じ）。アルファのブレンドは基本「保持」寄りにする
  struct BlendSpec {
    BOOL enable;
    D3D12_BLEND src, dest;
    D3D12_BLEND_OP op;
    D3D12_BLEND srcAlpha, destAlpha;
    D3D12_BLEND_OP opAlpha;
  };
  static constexpr BlendSpec kBlendSpecs[] = {
      // None: ブレンド無し
      {FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD},
      // Normal: Src * SrcA + Dest * (1 - SrcA)
      {TRUE, D3D12_BLEND_SRC_ALPHA, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_OP_ADD},
      // Add: Src * SrcA + Dest * 1
      {TRUE, D3D12_BLEND_SRC_ALPHA, D3D12_BLEND_ONE, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_OP_ADD},
      // Subtract: Dest * 1 - Src * SrcA
      {TRUE, D3D12_BLEND_SRC_ALPHA, D3D12_BLEND_ONE, D3D12_BLEND_OP_REV_SUBTRACT, D3D12_BLEND_ONE, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_OP_REV_SUBTRACT},
      // Multiply: Src * 0 + Dest * Src
      {TRUE, D3D12_BLEND_ZERO, D3D12_BLEND_SRC_COLOR, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_OP_ADD},
      // Screen: Src * (1 - Dest) + Dest * 1
      {TRUE, D3D12_BLEND_INV_DEST_COLOR, D3D12_BLEND_ONE, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_OP_ADD},
      // Premultiplied: Src * 1 + Dest * (1 - SrcA)
      {TRUE, D3D12_BLEND_ONE, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE, D3D12_BLEND_INV_SRC_ALPHA, D3D12_BLEND_OP_ADD},
  };
  static_assert(std::size(kBlendSpecs) == kBlendModePremultiplied + 1, "kBlendSpecs は BlendMode と同じ数だけ並べる");

  const int mi = static_cast<int>(m);
  const BlendSpec &spec = kBlendSpecs[(mi >= 0 && mi < static_cast<int>(std::size(kBlendSpecs))) ? mi : kBlendModeNormal];
  rt.BlendEnable = spec.enable;
  rt.SrcBlend = spec.src;
  rt.DestBlend = spec.dest;
  rt.BlendOp = spec.op;
  rt.SrcBlendAlpha = spec.srcAlpha;
  rt.DestBlendAlpha = spec.destAlpha;
  rt.BlendOpAlpha = spec.opAlpha;
  d.BlendState = b;

  // 深度ステンシル
  D3D12_DEPTH_STENCIL_DESC ds{};
  ds.DepthEnable = opt.enableDepth ? TRUE : FALSE;

  // 深度テストするかどうか と、書き込むかどうかを分ける
  if (opt.enableDepth && opt.enableDepthWrite) {
    ds.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
  } else {
    ds.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
  }

  ds.DepthFunc = opt.enableDepth ? D3D12_COMPARISON_FUNC_LESS_EQUAL
                                 : D3D12_COMPARISON_FUNC_ALWAYS;
  ds.StencilEnable = FALSE;

  d.DepthStencilState = ds;
  d.DSVFormat = opt.enableDepth ? (opt.dsvFormatOverride != DXGI_FORMAT_UNKNOWN ? opt.dsvFormatOverride : dsvFmt) : DXGI_FORMAT_UNKNOWN;

  // レンダーターゲット
  if (opt.disableRTV) {
      d.NumRenderTargets = 0;
      d.RTVFormats[0] = DXGI_FORMAT_UNKNOWN;
  } else {
      d.NumRenderTargets = 1;
      d.RTVFormats[0] = (opt.rtvFormatOverride != DXGI_FORMAT_UNKNOWN) ? opt.rtvFormatOverride : rtvFmt;
  }

  d.PrimitiveTopologyType = opt.topologyType;
  d.SampleDesc.Count = 1;
  d.SampleMask = D3D12_DEFAULT_SAMPLE_MASK;

  // キャッシュPSO設定
  d.CachedPSO = cachedPSO;

  // -------------------------------------------------------------
  // D3D12 Debug Layer のエラーブレークを一時的に無効化する
  // (キャッシュ不一致による強制終了を回避してフォールバックさせるため)
  // -------------------------------------------------------------
  Microsoft::WRL::ComPtr<ID3D12InfoQueue> infoQueue;
  bool pushedFilter = false;
  if (SUCCEEDED(device_->QueryInterface(IID_PPV_ARGS(&infoQueue)))) {
    D3D12_MESSAGE_ID denyIds[] = {D3D12_MESSAGE_ID_CREATEPIPELINESTATE_CACHEDBLOBDESCMISMATCH};
    D3D12_INFO_QUEUE_FILTER filter{};
    filter.DenyList.NumIDs = 1;
    filter.DenyList.pIDList = denyIds;
    if (SUCCEEDED(infoQueue->PushStorageFilter(&filter))) {
      pushedFilter = true;
    }
  }

  // ホットリロード中は、作れなかったときにデバッグレイヤーで止まらないようにする
  std::unique_ptr<ScopedNoBreakOnD3D12Error> noBreak;
  if (allowBuildFailure_) noBreak = std::make_unique<ScopedNoBreakOnD3D12Error>(device_.Get());

  HRESULT hr = device_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso_));

  // フィルター解除
  if (pushedFilter && infoQueue) {
    infoQueue->PopStorageFilter();
  }

  isCacheFallback_ = false;

  // キャッシュ付きで失敗した場合：キャッシュを破棄してリトライ
  if (FAILED(hr) && cachedPSO.pCachedBlob != nullptr) {
    static bool sAlreadyLogged = false;
    if (!sAlreadyLogged) {
      Log::Print(
          "[PipelineManager] PSOキャッシュ不一致を検出 → キャッシュを破棄して再構築します");
      Log::Print(
          "  ※ ルートシグネチャやシェーダーを変更した場合に発生します。以降の不一致ログは省略します。");
      sAlreadyLogged = true;
    }

    d.CachedPSO = {}; // キャッシュなし
    pso_.Reset();
    hr = device_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso_));
    isCacheFallback_ = true;
  }

  if (FAILED(hr)) {
    pso_.Reset();
    if (allowBuildFailure_) {
      // ホットリロード中の失敗（シェーダーの入出力がルートシグネチャ・入力レイアウトと合わない等）。
      // 呼び出し側が古いパイプラインを使い続ける。
      Log::Print("[GraphicsPipeline] PSO の作成に失敗しました（ホットリロード）。前のシェーダーのまま続けます");
      return;
    }
  }
  assert(SUCCEEDED(hr));
}

void GraphicsPipeline::TakeOver(GraphicsPipeline &other) {
  // 古い PSO・ルートシグネチャは、今記録中のフレームを GPU が終えるまで生かしておく
  Microsoft::WRL::ComPtr<ID3D12RootSignature> oldRoot = root_;
  Microsoft::WRL::ComPtr<ID3D12PipelineState> oldPso = pso_;
  DeferredReleaseQueue::DeferCall([oldRoot, oldPso]() mutable {
    oldPso.Reset();
    oldRoot.Reset();
  });

  root_ = std::move(other.root_);
  pso_ = std::move(other.pso_);
  if (!device_) device_ = other.device_;
  isCacheFallback_ = other.isCacheFallback_;
  other.Term();
}

Microsoft::WRL::ComPtr<ID3DBlob> GraphicsPipeline::GetSerializedBlob() const {
  if (!pso_)
    return nullptr;
  Microsoft::WRL::ComPtr<ID3DBlob> blob;
  pso_->GetCachedBlob(blob.GetAddressOf());
  return blob;
}

void GraphicsPipeline::BuildRootSignature_(RootSignatureType type) {
  // ====================
  // ルートシグネチャ
  // ====================
  // 既存ルートシグネチャ解放
  root_.Reset();

  D3D12_ROOT_PARAMETER params[19] = {}; // 最大は Water の 19 個
  D3D12_DESCRIPTOR_RANGE ranges[10] = {}; // t0(Tex), t1(EnvMap), t1(Depth), t1(SkinMat)等
  UINT paramCount = 0;

  switch (type) {
  case RootSignatureType::Object3D:
    // 0: CBV b0 (PS) マテリアル
    SetRootCbv(params[0], 0, D3D12_SHADER_VISIBILITY_PIXEL);

    // 1: CBV b0 (VS) トランスフォーム
    SetRootCbv(params[1], 0, D3D12_SHADER_VISIBILITY_VERTEX);

    // 2: SRV table t0 (PS) テクスチャ
    SetSrvTable(params[2], ranges[0], 0, D3D12_SHADER_VISIBILITY_PIXEL);

    // 3: CBV b1 (PS) 平行光源
    SetRootCbv(params[3], 1, D3D12_SHADER_VISIBILITY_PIXEL);

    // 4: CBV b2 (PS) カメラ
    SetRootCbv(params[4], 2, D3D12_SHADER_VISIBILITY_PIXEL);

    // 5: CBV b3 (PS) 点光源
    SetRootCbv(params[5], 3, D3D12_SHADER_VISIBILITY_PIXEL);

    // 6: CBV b4 (PS) スポットライト
    SetRootCbv(params[6], 4, D3D12_SHADER_VISIBILITY_PIXEL);

    // 7: CBV b5 (PS) エリアライト
    SetRootCbv(params[7], 5, D3D12_SHADER_VISIBILITY_PIXEL);

    // 8: SRV table t1 (PS) 環境マップ（キューブマップ）
    SetSrvTable(params[8], ranges[1], 1, D3D12_SHADER_VISIBILITY_PIXEL);

    // 9: SRV table t2 (PS) 法線マップ
    SetSrvTable(params[9], ranges[2], 2, D3D12_SHADER_VISIBILITY_PIXEL);

    // 10: SRV table t3 (PS) ラフネスマップ
    SetSrvTable(params[10], ranges[3], 3, D3D12_SHADER_VISIBILITY_PIXEL);

    // 11: SRV table t4 (PS) シャドウマップ
    SetSrvTable(params[11], ranges[4], 4, D3D12_SHADER_VISIBILITY_PIXEL);

    // 12: CBV b6 (ALL) 影のパラメータ（ShadowParams）
    SetRootCbv(params[12], 6, D3D12_SHADER_VISIBILITY_ALL);

    // 13: SRV table t5 (PS) SpotShadowAtlas（スポットライト影のアトラス）
    SetSrvTable(params[13], ranges[5], 5, D3D12_SHADER_VISIBILITY_PIXEL);

    // 14: CBV b7 (PS) スポットライト影の定数バッファ（SpotShadowCB）
    SetRootCbv(params[14], 7, D3D12_SHADER_VISIBILITY_PIXEL);

    paramCount = 15;
    break;

  case RootSignatureType::Object3DInstancing:
    // 0: CBV b0 (PS) マテリアル
    SetRootCbv(params[0], 0, D3D12_SHADER_VISIBILITY_PIXEL);

    // 1: SRV t1 (VS) インスタンスバッファ（StructuredBuffer）
    SetRootSrv(params[1], 1, D3D12_SHADER_VISIBILITY_VERTEX);

    // 2: SRV table t0 (PS) テクスチャ
    SetSrvTable(params[2], ranges[0], 0, D3D12_SHADER_VISIBILITY_PIXEL);

    // 3〜7 は Object3D と同じ（Directional/Camera/Point/Spot/Area）
    // 3: CBV b1 (PS) 平行光源
    SetRootCbv(params[3], 1, D3D12_SHADER_VISIBILITY_PIXEL);

    // 4: CBV b2 (PS) カメラ
    SetRootCbv(params[4], 2, D3D12_SHADER_VISIBILITY_PIXEL);

    // 5: CBV b3 (PS) 点光源
    SetRootCbv(params[5], 3, D3D12_SHADER_VISIBILITY_PIXEL);

    // 6: CBV b4 (PS) スポットライト
    SetRootCbv(params[6], 4, D3D12_SHADER_VISIBILITY_PIXEL);

    // 7: CBV b5 (PS) エリアライト
    SetRootCbv(params[7], 5, D3D12_SHADER_VISIBILITY_PIXEL);

    // 8: SRV table t1 (PS) 環境マップ（キューブマップ）
    SetSrvTable(params[8], ranges[2], 1, D3D12_SHADER_VISIBILITY_PIXEL);

    // 9: SRV table t2 (PS) 法線マップ
    SetSrvTable(params[9], ranges[3], 2, D3D12_SHADER_VISIBILITY_PIXEL);

    // 10: SRV table t3 (PS) ラフネスマップ
    SetSrvTable(params[10], ranges[4], 3, D3D12_SHADER_VISIBILITY_PIXEL);

    // 11: SRV table t4 (PS) シャドウマップ
    SetSrvTable(params[11], ranges[5], 4, D3D12_SHADER_VISIBILITY_PIXEL);

    // 12: CBV b6 (ALL) 影のパラメータ（ShadowParams）
    SetRootCbv(params[12], 6, D3D12_SHADER_VISIBILITY_ALL);

    // 13: SRV table t5 (PS) SpotShadowAtlas（スポットライト影のアトラス）
    SetSrvTable(params[13], ranges[6], 5, D3D12_SHADER_VISIBILITY_PIXEL);

    // 14: CBV b7 (PS) スポットライト影の定数バッファ（SpotShadowCB）
    SetRootCbv(params[14], 7, D3D12_SHADER_VISIBILITY_PIXEL);

    paramCount = 15;
    break;

  case RootSignatureType::Object3DSkin:
    // Object3D と同じスロット 0〜8 に加え、VS 用の SRV t1（行列パレット）を追加する
    // 0: CBV b0 (PS) マテリアル
    SetRootCbv(params[0], 0, D3D12_SHADER_VISIBILITY_PIXEL);

    // 1: CBV b0 (VS) トランスフォーム
    SetRootCbv(params[1], 0, D3D12_SHADER_VISIBILITY_VERTEX);

    // 2: SRV table t0 (PS) テクスチャ
    SetSrvTable(params[2], ranges[0], 0, D3D12_SHADER_VISIBILITY_PIXEL);

    // 3: CBV b1 (PS) 平行光源
    SetRootCbv(params[3], 1, D3D12_SHADER_VISIBILITY_PIXEL);

    // 4: CBV b2 (PS) カメラ
    SetRootCbv(params[4], 2, D3D12_SHADER_VISIBILITY_PIXEL);

    // 5: CBV b3 (PS) 点光源
    SetRootCbv(params[5], 3, D3D12_SHADER_VISIBILITY_PIXEL);

    // 6: CBV b4 (PS) スポットライト
    SetRootCbv(params[6], 4, D3D12_SHADER_VISIBILITY_PIXEL);

    // 7: CBV b5 (PS) エリアライト
    SetRootCbv(params[7], 5, D3D12_SHADER_VISIBILITY_PIXEL);

    // 8: SRV table t1 (PS) 環境マップ
    SetSrvTable(params[8], ranges[1], 1, D3D12_SHADER_VISIBILITY_PIXEL);

    // 9: SRV table t2 (PS) 法線マップ
    SetSrvTable(params[9], ranges[2], 2, D3D12_SHADER_VISIBILITY_PIXEL);

    // 10: SRV table t3 (PS) ラフネスマップ
    SetSrvTable(params[10], ranges[3], 3, D3D12_SHADER_VISIBILITY_PIXEL);

    // 11: SRV table t4 (PS) シャドウマップ
    SetSrvTable(params[11], ranges[4], 4, D3D12_SHADER_VISIBILITY_PIXEL);

    // 12: CBV b6 (ALL) 影のパラメータ（ShadowParams）
    SetRootCbv(params[12], 6, D3D12_SHADER_VISIBILITY_ALL);

    // 13: SRV t1 (VS) スキン行列パレット（StructuredBuffer<float4x4>）
    SetRootSrv(params[Object3DRootParam::kSkinMatrices], 1, D3D12_SHADER_VISIBILITY_VERTEX);

    // 14: SRV table t5 (PS) SpotShadowAtlas（スポットライト影のアトラス）
    SetSrvTable(params[14], ranges[5], 5, D3D12_SHADER_VISIBILITY_PIXEL);

    // 15: CBV b7 (PS) スポットライト影の定数バッファ（SpotShadowCB）
    SetRootCbv(params[15], 7, D3D12_SHADER_VISIBILITY_PIXEL);

    paramCount = 16;
    break;

  case RootSignatureType::Sprite:
    // 0: CBV b0 (PS) マテリアル
    SetRootCbv(params[0], 0, D3D12_SHADER_VISIBILITY_PIXEL);

    // 1: CBV b0 (VS) トランスフォーム
    SetRootCbv(params[1], 0, D3D12_SHADER_VISIBILITY_VERTEX);

    // 2: SRV table t0 (PS) テクスチャ
    SetSrvTable(params[2], ranges[0], 0, D3D12_SHADER_VISIBILITY_PIXEL);

    paramCount = 3;
    break;

  case RootSignatureType::FogOverlay:
    // 0: CBV b0 (PS) フォグのパラメータ
    SetRootCbv(params[0], 0, D3D12_SHADER_VISIBILITY_PIXEL);

    paramCount = 1;
    break;



  case RootSignatureType::Primitive3D:
    // 0: CBV b0 (VS) ビュー・プロジェクション行列
    SetRootCbv(params[0], 0, D3D12_SHADER_VISIBILITY_VERTEX);
    paramCount = 1;
    break;
  case RootSignatureType::PostProcess:
    // 0: SRV table t0 (PS) テクスチャ
    SetSrvTable(params[0], ranges[0], 0, D3D12_SHADER_VISIBILITY_PIXEL);

    // 1: Root32BitConstants b0 (PS) ポストエフェクトのパラメータ（uint32 × 4）
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].Constants.ShaderRegister = 0; // b0
    params[1].Constants.RegisterSpace = 0;
    params[1].Constants.Num32BitValues = 4;

    // 2: SRV table t1 (PS) 深度テクスチャ
    SetSrvTable(params[2], ranges[3], 1, D3D12_SHADER_VISIBILITY_PIXEL);

    // 3: CBV b1 (PS) 逆プロジェクション行列 / マテリアル
    SetRootCbv(params[3], 1, D3D12_SHADER_VISIBILITY_PIXEL);

    paramCount = 4;
    break;

  case RootSignatureType::GPUParticle:
    // GPU Particle 描画用ルートシグネチャ
    // 0: CBV b0 (VS) ビューごとの定数（viewProjection + billboardMatrix）
    SetRootCbv(params[0], 0, D3D12_SHADER_VISIBILITY_VERTEX);

    // 1: SRV table t0 (VS) パーティクルの StructuredBuffer
    SetSrvTable(params[1], ranges[0], 0, D3D12_SHADER_VISIBILITY_VERTEX);

    // 2: SRV table t0 (PS) テクスチャ
    SetSrvTable(params[2], ranges[1], 0, D3D12_SHADER_VISIBILITY_PIXEL); // t0 (PS)

    paramCount = 3;
    break;

  case RootSignatureType::Water:
    // Object3D と同じ 0〜10 に加え、b6 (ALL) に WaterParams を追加する
    // 0: CBV b0 (PS) マテリアル
    SetRootCbv(params[0], 0, D3D12_SHADER_VISIBILITY_PIXEL);

    // 1: CBV b0 (VS) トランスフォーム
    SetRootCbv(params[1], 0, D3D12_SHADER_VISIBILITY_VERTEX);

    // 2: SRV table t0 (PS) テクスチャ（法線マップ）
    SetSrvTable(params[2], ranges[0], 0, D3D12_SHADER_VISIBILITY_PIXEL);

    // 3: CBV b1 (PS) 平行光源
    SetRootCbv(params[3], 1, D3D12_SHADER_VISIBILITY_PIXEL);

    // 4: CBV b2 (PS) カメラ
    SetRootCbv(params[4], 2, D3D12_SHADER_VISIBILITY_PIXEL);

    // 5: CBV b3 (PS) 点光源
    SetRootCbv(params[5], 3, D3D12_SHADER_VISIBILITY_PIXEL);

    // 6: CBV b4 (PS) スポットライト
    SetRootCbv(params[6], 4, D3D12_SHADER_VISIBILITY_PIXEL);

    // 7: CBV b5 (PS) エリアライト
    SetRootCbv(params[7], 5, D3D12_SHADER_VISIBILITY_PIXEL);

    // 8: SRV table t1 (PS) 環境マップ（キューブマップ）
    SetSrvTable(params[8], ranges[1], 1, D3D12_SHADER_VISIBILITY_PIXEL);

    // 9: SRV table t2 (PS) 法線マップ
    SetSrvTable(params[9], ranges[2], 2, D3D12_SHADER_VISIBILITY_PIXEL);

    // 10: SRV table t3 (PS) ラフネスマップ
    SetSrvTable(params[10], ranges[3], 3, D3D12_SHADER_VISIBILITY_PIXEL);

    // 11: CBV b6 (ALL) WaterParams（VS と PS で共有）
    SetRootCbv(params[11], 6, D3D12_SHADER_VISIBILITY_ALL);

    // 12: SRV table t4 (VS, PS) InteractiveWave の高さマップ
    SetSrvTable(params[12], ranges[4], 4, D3D12_SHADER_VISIBILITY_ALL);

    // 13: SRV table t5 (PS) 泡の判定に使う深度テクスチャ
    SetSrvTable(params[13], ranges[5], 5, D3D12_SHADER_VISIBILITY_PIXEL);

    // 14: SRV table t6 (PS) シーンカラー（水を描く前の画面のコピー。屈折用）
    SetSrvTable(params[14], ranges[6], 6, D3D12_SHADER_VISIBILITY_PIXEL);

    // 15: CBV b7 (PS) 影のパラメータ（ShadowParams。平行光源の影。Object3D の b6 と同じバッファを載せる）
    //     Water は b6 を WaterParams に使っているため、レジスタだけずらして受け取る
    SetRootCbv(params[15], 7, D3D12_SHADER_VISIBILITY_PIXEL);

    // 16: SRV table t7 (PS) シャドウマップ（平行光源のシャドウマップ。海面に影を落とす）
    SetSrvTable(params[16], ranges[7], 7, D3D12_SHADER_VISIBILITY_PIXEL);

    // 17: SRV table t8 (VS, PS) FFT オーシャンの変位（RenderFFTOcean。x: Dx, y: 高さ, z: Dz, w: ∂Dx/∂z）
    SetSrvTable(params[17], ranges[8], 8, D3D12_SHADER_VISIBILITY_ALL);

    // 18: SRV table t9 (PS) FFT オーシャンの傾き（x: ∂h/∂x, y: ∂h/∂z, z: ∂Dx/∂x, w: ∂Dz/∂z）
    SetSrvTable(params[18], ranges[9], 9, D3D12_SHADER_VISIBILITY_PIXEL);

    paramCount = 19;
    break;

  default:
    // Compute 用のルートシグネチャは PipelineManager::CreateCompute で作成する
    assert(false && "Compute RootSignatureType is not supported by GraphicsPipeline");
    break;
  }

  // ====================
  // 静的サンプラー
  // ====================
  D3D12_STATIC_SAMPLER_DESC samplers[4] = {};

  // s0: リニア（ラップ）
  samplers[0] = MakeStaticSampler(0, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_SHADER_VISIBILITY_PIXEL, D3D12_COMPARISON_FUNC_NEVER);

  // s1: ポイント（深度のサンプリングなど用）
  samplers[1] = MakeStaticSampler(1, D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_SHADER_VISIBILITY_PIXEL, D3D12_COMPARISON_FUNC_NEVER);

  // s2: リニア（クランプ）
  samplers[2] = MakeStaticSampler(2, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_SHADER_VISIBILITY_ALL, D3D12_COMPARISON_FUNC_NEVER);

  // s3: 影の深度比較（PCF 用）
  // 深度比較つきバイリニアフィルタ。1タップで 2x2 の比較結果が補間されるため、
  // シェーダ側の 3x3 タップと合わせて実質 6x6 相当の滑らかさになる。
  samplers[3] = MakeStaticSampler(3, D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_SHADER_VISIBILITY_ALL, D3D12_COMPARISON_FUNC_LESS_EQUAL, D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE);

  // ====================
  // シリアライズ
  // ====================
  // ルートシグネチャ作成
  D3D12_ROOT_SIGNATURE_DESC desc{};
  desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
  desc.pParameters = params;
  desc.NumParameters = paramCount;
  desc.pStaticSamplers = samplers;
  desc.NumStaticSamplers = 4u;

  Microsoft::WRL::ComPtr<ID3DBlob> sig;
  Microsoft::WRL::ComPtr<ID3DBlob> err;
  HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1,
                                           sig.GetAddressOf(), err.GetAddressOf());

  if (FAILED(hr)) {
    if (err) {
      OutputDebugStringA((char *)err->GetBufferPointer());
    }
    return; // ここで抜ける（Release でもクラッシュしない）
  }

  hr = device_->CreateRootSignature(0, sig->GetBufferPointer(),
                                    sig->GetBufferSize(), IID_PPV_ARGS(&root_));
  assert(SUCCEEDED(hr));
  root_->SetName(L"GraphicsPipeline::RootSignature");
}

} // namespace Chaso
