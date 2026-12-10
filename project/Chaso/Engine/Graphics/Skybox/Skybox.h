#pragma once
#include "Render/FrameResource.h" // Chaso::DynamicCB
#include "Math/MathTypes.h"
#include "BufferUtil.h"
#include "EngineTypes.h"
#include <d3d12.h>
#include <vector>
#include <wrl/client.h>

namespace Chaso {
/// @class Skybox
/// @brief 全天を覆うスカイボックス（背景）の描画を管理するクラス
/// @details 内向きの立方体メッシュを自動生成し、カメラの移動に追従させることで無限遠の背景を表現する。
class Skybox {
public:
  /// @brief コンストラクタ（GPU リソースは Initialize で作る）
  Skybox() = default;
  /// @brief デストラクタ（頂点・インデックスバッファを遅延解放キューへ渡す）
  ~Skybox();

  /// @brief 初期化（Device 依存リソースの作成とメッシュ生成）
  /// @param device D3D12 デバイス
  void Initialize(ID3D12Device *device);

  /// @brief transform_ からワールド行列を作り、WVP 行列を更新する（毎フレーム呼ぶ）
  /// @param view ビュー行列
  /// @param proj プロジェクション行列
  void Update(const Chaso::Matrix4x4 &view, const Chaso::Matrix4x4 &proj);

  /// @brief 現在の行列・マテリアルで描画する
  /// @param cmdList コマンドリスト
  /// @note 非表示またはバッファ未作成なら何もしない。
  void Draw(ID3D12GraphicsCommandList *cmdList);

  /// @brief ワールド行列を外部から指定して描画する（コマンドキュー用）
  /// @param cmdList コマンドリスト
  /// @param world   使用するワールド行列（ビュー・プロジェクションは RenderContext から取る）
  void Draw(ID3D12GraphicsCommandList *cmdList, const Chaso::Matrix4x4 &world);

  /// @brief スカイボックスに使用するテクスチャ（SRV）を設定する
  /// @param srvGPUHandle テクスチャの GPU ハンドル
  void SetTexture(D3D12_GPU_DESCRIPTOR_HANDLE srvGPUHandle) {
    textureSrv_ = srvGPUHandle;
  }

  /// @brief トランスフォーム情報を取得する（読み書き可能）
  /// @return Transform への参照
  Transform &T() { return transform_; }

  /// @brief マテリアル情報を取得する（読み書き可能）
  /// @return Material へのポインタ
  Material *Mat() { return cbMat_.dyn.Ptr(); }

  /// @brief 可視状態を設定する
  /// @param v true で表示
  void SetVisible(bool v) { visible_ = v; }

  /// @brief 可視状態か確認する
  /// @return 可視なら true
  bool Visible() const { return visible_; }

private:
  /// @brief 内向きのボックスメッシュデータを構築する
  void BuildBox_();

  /// @brief 頂点データを GPU に転送する
  void UploadVB_();

  /// @brief インデックスデータを GPU に転送する
  void UploadIB_();

  /// @struct VB
  /// @brief 頂点バッファ管理構造体
  struct VB {
    Microsoft::WRL::ComPtr<ID3D12Resource> resource; ///< 頂点バッファ
    D3D12_VERTEX_BUFFER_VIEW view{};                 ///< 頂点バッファビュー
    uint32_t vertexCount = 0;                        ///< 頂点数
  };

  /// @struct IB
  /// @brief インデックスバッファ管理構造体
  struct IB {
    Microsoft::WRL::ComPtr<ID3D12Resource> resource; ///< インデックスバッファ
    D3D12_INDEX_BUFFER_VIEW view{};                  ///< インデックスバッファビュー
    uint32_t indexCount = 0;                         ///< インデックス数
  };

  /// @struct WvpCB
  /// @brief 行列用定数バッファ
  struct WvpCB {
    Chaso::DynamicCB<TransformationMatrix> dyn; ///< 値は CPU 側。バインド時に今フレームの領域へ送る（CPU/GPU 並行のため）
  };

  /// @struct MaterialCB
  /// @brief マテリアル用定数バッファ
  struct MaterialCB {
    Chaso::DynamicCB<Material> dyn; ///< 値は CPU 側。バインド時に今フレームの領域へ送る（CPU/GPU 並行のため）
  };

  /// @struct LightCB
  /// @brief ライト用定数バッファ
  struct LightCB {
    Chaso::DynamicCB<DirectionalLight> dyn; ///< 値は CPU 側。バインド時に今フレームの領域へ送る（CPU/GPU 並行のため）
  };

private:
  Microsoft::WRL::ComPtr<ID3D12Device> device_; ///< D3D12 デバイス

  std::vector<VertexData> vertices_; ///< CPU 側の頂点データ配列
  std::vector<uint16_t> indices_;   ///< CPU 側のインデックスデータ配列

  VB vb_{};                                  ///< 頂点バッファ
  IB ib_{};                                  ///< インデックスバッファ
  WvpCB cbWvp_{};                           ///< 行列用定数バッファ
  MaterialCB cbMat_{};                      ///< マテリアル用定数バッファ
  LightCB cbLight_{};                       ///< ライト用定数バッファ（ダミー。強度 0）
  D3D12_GPU_DESCRIPTOR_HANDLE textureSrv_{}; ///< 背景テクスチャの SRV

  Transform transform_{{100, 100, 100}, {0, 0, 0}, {0, 0, 0}}; ///< スカイボックスのトランスフォーム

  bool visible_ = true; ///< false なら描画しない
};

} // namespace Chaso
