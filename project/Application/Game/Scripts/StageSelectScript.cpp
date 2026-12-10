#include "ECS/ScriptableEntity.h"
#include "ECS/ScriptRegistry.h"
#include "Common/Log/Log.h"
#include "Input/Input.h"
#include "RenderCommon.h"
#include "Engine/Render/RenderContext.h"
#include "Framework/App.h"
#include "Game/Framework/GameInput.h"
#include "Game/Framework/ShoreVisit.h"
#include "Game/Framework/StageProgress.h"
#include "Game/Framework/StateMachine.h"
#include "Game/Framework/TransitionDemo.h"
#include "Game/Framework/UnderwaterLook.h"
#include "Game/Framework/WaterCameraFx.h"
#include "Game/Framework/UiLayout.h"
#include "Scene.h"
#include "SceneFlow.h"

#if RC_ENABLE_IMGUI
#include "imgui/imgui.h"
#endif

#include <Windows.h>
#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

/// @class StageSelectScript
/// @brief ステージセレクト（航路選択）。5 つの面を「水面の断面図」に並べて選ばせる
/// @details
///   構成:
///     - 背景の波は Select.json 側の WaterComponent と真上視点のカメラ（Result と同じ作り）。
///       このスクリプトは 2D の HUD だけを描く。
///     - 上段の海図パネル: 水面の線を横に引き、水上の面は線の上、水中の面は線の下に丸を置く。
///       中間の洞窟 3 面（2〜4）は岩の天井と床で囲って「洞窟の中」であることを見せる。
///       丸どうしを航路の線で結び、クリア済みの区間は浅葱で塗る。
///     - 下段の情報パネル: 選択中の面の名前・欧文・環境（水上／水中・外洋／洞窟）・最高得点・状態。
///     - 進行（解放・クリア・最高得点）は StageProgress から読む。未解放の面は錠前を描いて選べない。
///     - 海図の一番左は「浜辺」（砂浜の断面。パラソルと歯車の丸）。選ぶと情報パネルも砂浜になり、
///       選んでいる間はカメラを左の波打ち際の上へ滑らせ、決定すると UI を消しながら一面の砂浜の上まで寄せ、
///       浜辺シーン（Shore）へ "shore" で遷移する（設定・操作説明はそちら）。Shore のカメラは砂浜の上と同じ位置なので継ぎ目なくつながり、
///       戻ってきたときはカメラを砂浜の上に置いた状態で始まり、浜辺を選んだまま波打ち際の上へ滑って戻る
///       （ShoreVisit で受け渡す）。
///   入力:
///     ←→ / A D / 十字キー / 左スティック で面を選ぶ（未解放の面は飛ばさず止まる）、
///     Space / Enter / A ボタン / クリックで出航（浜辺なら浜辺シーンへ）、ESC / B ボタンでタイトルへ。
///   遷移:
///     Title から Dive 遷移で入ってきたときは深海から浮上してから UI を出す（Result と同じ RiseSequence）。
///     出航すると UI を消して水へ飛び込み（DiveSequence）、"dive" 遷移でステージへ。
///     ステージ側は DeepRiseIntroScript が深海からの浮上で受け取る。
///
///   JSON (scriptDataList) で設定できる項目:
///     "titleText" / "subtitleText" : 見出し
///   遷移は遷移表（Resources/SceneFlow.json）で決まる:
///     きっかけ "back"  : ESC で戻る
///     きっかけ "stage" : 出航（遷移先を $arg にすると、選んだステージのシーンへ行く）
///                        演出が "dive" のときだけ飛び込み演出を挟む
///     "fontPath"        : フォント
///     "dimAlpha" / "panelColor" / "accentColor" / "selectedColor"
///     "uiFadeTime"      : 出航を決めてから UI が消えきるまで（秒）
///     "dive*" / "rise*" / "underwater" : Result と同じキー
///     "shoreCameraX"   : 浜辺を選んだときにカメラを横へずらす量（m。波打ち際が見える位置。
///                        砂浜は Select.json の TitleReefScript が作る）
///     "shoreSandX"     : 浜辺で決定したとき、浜辺シーンへ移る前にカメラを寄せる位置（m。一面が砂になる位置。
///                        Shore.json のカメラ X をこれと同じにしておくと、浜辺シーンとの行き来が継ぎ目なくつながる）
///     "shoreSlideTime" : カメラが 海⇔波打ち際、波打ち際⇔砂浜 をそれぞれ移動しきるまで（秒）
///
///   設計（クラス設計の課題として導入したパターン）:
///     - State パターン: 面を選んでいる / 出航・戻るを決めた後の退出演出（UI フェード → 飛び込み）/
///       遷移待ち、の 3 状態を StateMachine<StageSelectScript> の状態クラスにした（Result と同じ構成）。
///       以前は decided_ / leaving_ の bool 2 つの組み合わせで表していた。
///     - メニュー項目の Command 化はしていない: この画面の選択肢は「5 つの面」で、どれを選んでも
///       「その面のシーンへ出航する」という同じ処理になり、違いはシーン名（StageProgress::Info のデータ）だけのため。
///       項目ごとに振る舞いが変わらないものをクラスに分けるより、データ（ステージ表）で持つほうが素直と判断した。
class StageSelectScript : public Chaso::ScriptableEntity {
public:
  /// @brief 設定項目を JSON に書き出す
  /// @return 設定項目（演出パラメータ dive / rise / underwater を含む）を格納した JSON
  nlohmann::json Serialize() override {
    auto v4 = [](const Chaso::Vector4 &c) { return nlohmann::json{c.x, c.y, c.z, c.w}; };
    nlohmann::json j = {
        {"titleText", titleText_},
        {"subtitleText", subtitleText_},
        {"fontPath", fontPath_},
        {"dimAlpha", dimAlpha_},
        {"panelColor", v4(panelColor_)},
        {"accentColor", v4(accentColor_)},
        {"selectedColor", v4(selectedColor_)},
        {"uiFadeTime", uiFadeTime_},
        {"shoreCameraX", shoreCameraX_},
        {"shoreSandX", shoreSandX_},
        {"shoreSlideTime", shoreSlideTime_},
    };
    j["underwater"] = look_.ToJson();
    diveParams_.WriteJson(j);
    riseParams_.WriteJson(j);
    return j;
  }

  /// @brief JSON から設定項目を読み込む
  /// @param j 読み込み元の JSON（存在し型が合うキーだけ反映する）
  void Deserialize(const nlohmann::json &j) override {
    // キーが存在し型が一致する場合だけ上書きするヘルパー（数値 / 文字列 / RGBA 配列）
    auto readF = [&](const char *key, float &out) {
      if (j.contains(key) && j[key].is_number()) out = j[key].get<float>();
    };
    auto readS = [&](const char *key, std::string &out) {
      if (j.contains(key) && j[key].is_string()) out = j[key].get<std::string>();
    };
    auto readVec4 = [&](const char *key, Chaso::Vector4 &out) {
      if (!j.contains(key)) return;
      const auto &c = j[key];
      if (c.is_array() && c.size() >= 4) {
        out = {c[0].get<float>(), c[1].get<float>(), c[2].get<float>(), c[3].get<float>()};
      }
    };
    readS("titleText", titleText_);
    readS("subtitleText", subtitleText_);
    readS("fontPath", fontPath_);
    readF("dimAlpha", dimAlpha_);
    readVec4("panelColor", panelColor_);
    readVec4("accentColor", accentColor_);
    readVec4("selectedColor", selectedColor_);
    readF("uiFadeTime", uiFadeTime_);
    readF("shoreCameraX", shoreCameraX_);
    readF("shoreSandX", shoreSandX_);
    readF("shoreSlideTime", shoreSlideTime_);
    if (j.contains("underwater")) look_.FromJson(j["underwater"]);
    diveParams_.ReadJson(j);
    riseParams_.ReadJson(j);
  }

  /// @brief インスペクタに選択状態と各面の進行を表示し、デバッグ用の全解放・進行リセットを操作させる
  void OnImGui() override {
#if RC_ENABLE_IMGUI
    StageProgress &prog = StageProgress::Get();
    ImGui::Text("state=%s  selected=%d  highestUnlocked=%d", fsm_.CurrentName(), selected_ + 1,
                prog.HighestUnlocked() + 1);
    bool all = prog.UnlockAll();
    if (ImGui::Checkbox("Unlock All (debug, not saved)", &all)) prog.SetUnlockAll(all);
    if (ImGui::Button("Reset Progress")) prog.ResetAll();
    for (int i = 0; i < StageProgress::kStageCount; ++i) {
      ImGui::Text("%d %s  unlocked=%d cleared=%d best=%d", i + 1, StageProgress::Info(i).sceneName,
                  prog.IsUnlocked(i) ? 1 : 0, prog.IsCleared(i) ? 1 : 0, prog.BestScore(i));
    }
#endif
  }

protected:
  /// @brief フォントを読み込み、初期選択を決め、Dive 遷移で入ったときは浮上演出を始める
  void OnCreate() override {
    Chaso::SetWaterObstacles(nullptr, 0);

    // 実解像度と 1280x720 の比率に合わせた大きさでフォントを読み込む（拡大でぼやけないように）
    float w = 1280.0f, h = 720.0f;
    if (Chaso::SceneContext *ctx = GetSceneContext()) {
      if (ctx->app && ctx->app->width > 0 && ctx->app->height > 0) {
        w = static_cast<float>(ctx->app->width);
        h = static_cast<float>(ctx->app->height);
      }
    }
    fontScale_ = (std::min)(w / kDesignW, h / kDesignH);
    if (fontScale_ <= 0.0f) fontScale_ = 1.0f;
    auto load = [&](float designPx, uint32_t atlas) {
      const int handle = Chaso::LoadFont(fontPath_, std::round(designPx * fontScale_), atlas);
      if (handle < 0) Chaso::Log::Print("[StageSelectScript] failed to load font: " + fontPath_);
      return handle;
    };
    headingFont_ = load(kHeadingPx, 1024);
    nameFont_ = load(kNamePx, 1024);
    nodeFont_ = load(kNodePx, 1024);
    labelFont_ = load(kLabelPx, 1024);

    StageProgress &prog = StageProgress::Get();
    // 戻ってきたときは前回の位置。今回のクリアで新しく開いた面があればそこへ
    selected_ = prog.LastSelected();
    highlight_ = -1;
    if (const int unlocked = prog.JustUnlocked(); unlocked >= 0) {
      selected_ = unlocked;
      highlight_ = unlocked;
      prog.ConsumeJustUnlocked();
    }
    if (!prog.IsUnlocked(selected_)) selected_ = prog.HighestUnlocked();

    if (Chaso::Input *in = Chaso::Input::GetInstance()) in->GetGameMousePosition(lastMouseX_, lastMouseY_);

    // 面を選ぶ状態から始め、Title から Dive 遷移で入ったときは UI を隠して深海から浮上させる
    EnterChoosing();
    uiAlpha_ = 1.0f;
    uiFadeIn_ = -1.0f;
    demoT_ = 0.0f;
    if ((diveParams_.enabled && diveParams_.bubbles) || (riseParams_.enabled && riseParams_.bubbles)) {
      bubbles_.Spawn(GetScene(), "SelectBubbles");
    }
    // 浜辺シーンから戻ってきたときは、カメラを砂浜の上に置いた状態で始める
    // （Shore のカメラと同じ位置なので、演出なしの "cut" 遷移で継ぎ目なくつながる）。
    // 浜辺を選んだ状態にするので、ChoosingState がカメラを波打ち際の上まで滑らせて戻す。UI はフェードインさせる
    if (ShoreVisit::ConsumeReturning()) {
      selected_ = kShoreIndex;
      shoreBlend_ = 1.0f;
      sandBlend_ = 1.0f;
      UpdateShoreCamera(0.0f, ShoreView::Sand);
      uiAlpha_ = 0.0f;
      uiFadeIn_ = 0.0f;
    }
    if (Chaso::SceneContext *ctx = GetSceneContext()) {
      if (riseParams_.enabled && ctx->IsPlaying() && ctx->lastTransition == Chaso::SceneTransition::Dive) {
        Chaso::Scene *scene = GetScene();
        if (rise_.Begin(WaterCameraFx::FindMainCamera(scene), WaterCameraFx::FindWaterY(scene), riseParams_,
                        look_, &bubbles_)) {
          uiAlpha_ = 0.0f;
          uiFadeIn_ = 0.0f;
        }
      }
    }
  }

  /// @brief 演出用タイマー・浮上・UI のフェードインを進め、その後は現在の状態
  ///        （面の選択 / 退出演出 / 遷移待ち）に処理を任せる
  /// @param deltaTime 前フレームからの経過時間（秒）
  void OnUpdate(float deltaTime) override {
    if (deltaTime <= 0.0f) return;
    // 選択の弾み（bump_）と揺れ（shake_）は 1 → 0 へそれぞれの時間で減衰させる
    time_ += deltaTime;
    if (bump_ > 0.0f) bump_ = (std::max)(0.0f, bump_ - deltaTime / kBumpTime);
    if (shake_ > 0.0f) shake_ = (std::max)(0.0f, shake_ - deltaTime / kShakeTime);

    // 浮上中は操作させず、浮上が止まってから UI をフェードインさせる
    if (rise_.IsActive()) rise_.Update(deltaTime);
    if (rise_.IsMoving()) return;
    if (uiFadeIn_ >= 0.0f) {
      uiFadeIn_ += deltaTime;
      uiAlpha_ = WaterCameraFx::Smooth01(uiFadeIn_ / (std::max)(uiFadeTime_, 1e-3f));
      if (uiAlpha_ >= 1.0f) { uiAlpha_ = 1.0f; uiFadeIn_ = -1.0f; }
    }

    fsm_.Update(*this, deltaTime);
  }

  /// @brief 飛び込み・浮上演出を終わらせ、泡とフォントを解放する
  void OnDestroy() override {
    if (dive_.IsActive()) dive_.End(/*restoreCamera=*/true);
    if (rise_.IsActive()) rise_.End();
    bubbles_.Destroy();
    auto unload = [](int &handle) {
      if (handle >= 0) {
        Chaso::UnloadFont(handle);
        handle = -1;
      }
    };
    unload(headingFont_);
    unload(nameFont_);
    unload(nodeFont_);
    unload(labelFont_);
  }

  /// @brief 1280x720 基準のレイアウトを実解像度へ合わせ、HUD 全体（見出し・海図・情報・操作説明）を描く
  void OnRender() override {
    if (uiAlpha_ <= 0.0f) return;
    // 縦横の小さいほうの倍率で拡大し、余った分は左右または上下に均等に空ける（レターボックス）
    float screenW = 1280.0f, screenH = 720.0f;
    auto &rc = Chaso::GetRenderContext();
    UiLayout::GetScreenSize(screenW, screenH);
    L_ = UiLayout::Layout::Fit(screenW, screenH, fontScale_);

    if (dimAlpha_ > 0.0f) UiBox({0.0f, 0.0f}, {screenW, screenH}, {0.02f, 0.03f, 0.06f, dimAlpha_});

    DrawHeading();
    DrawChart();
    DrawInfo();
    // 浜辺のメニュー（PauseMenuScript）を開いている間は、その下に出るメニュー側の操作説明と重なるので出さない
    const Chaso::SceneContext *ctx = rc.Ctx();
    DrawHint();
  }

private:
  // ------------------------------------------------------------------
  // 状態（State パターン。定義はクラスの後ろ）
  // ------------------------------------------------------------------
  class ChoosingState; ///< 面を選んでいる
  class LeavingState;  ///< 出航・戻るを決めた後の退出演出（UI フェード → 飛び込み → dive 遷移の要求）
  class ShoreLeavingState; ///< 浜辺へ行くと決めた後（UI フェード＋カメラを砂浜の上へ寄せきる → "shore" 遷移の要求）
  class DecidedState;  ///< 遷移を要求済み（フェード待ち）

  // ------------------------------------------------------------------
  // レイアウト（1280x720 基準）
  // ------------------------------------------------------------------
  static constexpr float kDesignW = 1280.0f;
  static constexpr float kDesignH = 720.0f;

  // 海図パネル
  static constexpr float kChartL = 110.0f;
  static constexpr float kChartT = 128.0f;
  static constexpr float kChartR = 1170.0f;
  static constexpr float kChartB = 446.0f;
  static constexpr float kSurfaceY = 262.0f; ///< 水面の線
  static constexpr float kAboveY = 234.0f;   ///< 水上の面の丸（水面に浮かぶ位置）
  static constexpr float kBelowY = 350.0f;   ///< 水中の面の丸
  static constexpr float kNodeR = 26.0f;
  // 浜辺（海図の左端。砂浜は kShoreLineX で水面に入り、そこから kShelfW かけて海底へ下る）
  static constexpr float kShoreLineX = kChartL + 190.0f; ///< 波打ち際（砂浜が水面と交わる X）
  static constexpr float kShelfW = 160.0f;               ///< 波打ち際から海底まで砂が続く幅（洞窟の手前まで）
  static constexpr float kBeachRise = 30.0f;             ///< 海図の左端での砂浜の高さ（水面から）
  static constexpr float kShoreNodeX = kChartL + 95.0f;  ///< 浜辺の丸の X
  static constexpr float kShoreNodeY = 220.0f;           ///< 浜辺の丸の Y（砂の上に置く）
  static constexpr float kFirstStageX = kChartL + 260.0f; ///< 第 1 面の丸の X（浜辺のぶん右へ寄せる）
  static constexpr float kLastStageX = kChartR - 110.0f;  ///< 最終面の丸の X
  /// @brief カメラの向かう先
  enum class ShoreView {
    Sea,   ///< 元の海の上
    Shore, ///< 波打ち際（浜辺を選んでいる間）
    Sand,  ///< 一面の砂浜（浜辺シーンへ移る直前・戻ってきた直後）
  };
  static constexpr int kShoreIndex = -1; ///< selected_ がこの値なら浜辺を選んでいる
  static constexpr int kNoNode = -2;     ///< HitTestNodes がどの丸にも重ならなかったときの値
  // 洞窟の岩（天井と床の帯）。面の名前と重ならないように、名前の外側に置く
  //   天井: kRoofT〜kRoofBase が岩の帯、そこから下へ最大 kToothMax の牙
  //         水上の面の名前は kAboveY - kNodeR - 12 - 22 = 174 から始まるので、牙の先（170）より下
  //   床  : kFloorBase〜kFloorB が岩の帯、そこから上へ最大 kToothMax の牙
  //         水中の面の名前は kBelowY + kNodeR + 12 = 388 から約 20px なので、牙の先（406）より上
  static constexpr float kRoofT = kChartT + 12.0f;
  static constexpr float kRoofBase = kChartT + 32.0f;
  static constexpr float kFloorBase = kChartB - 30.0f;
  static constexpr float kFloorB = kChartB - 12.0f;
  static constexpr float kToothMax = 10.0f;

  // 情報パネル
  static constexpr float kInfoL = 250.0f;
  static constexpr float kInfoT = 468.0f;
  static constexpr float kInfoR = 1030.0f;
  static constexpr float kInfoB = 640.0f;

  static constexpr float kHeadingPx = 44.0f;
  static constexpr float kNamePx = 40.0f;
  static constexpr float kNodePx = 26.0f;
  static constexpr float kLabelPx = 22.0f;

  static constexpr float kBumpTime = 0.16f;
  static constexpr float kShakeTime = 0.3f;
  static constexpr float kPulsePeriod = 1.4f;
  static constexpr float kLeaveRetrySeconds = 1.0f;

  static constexpr Chaso::Vector4 kInk = {0.95f, 0.93f, 0.87f, 1.0f};
  static constexpr Chaso::Vector4 kMuted = {0.66f, 0.70f, 0.76f, 1.0f};
  static constexpr Chaso::Vector4 kDim = {0.40f, 0.44f, 0.50f, 1.0f};
  static constexpr Chaso::Vector4 kShu = {0.80f, 0.19f, 0.13f, 1.0f};
  static constexpr Chaso::Vector4 kGold = {0.88f, 0.74f, 0.38f, 1.0f};
  static constexpr Chaso::Vector4 kSea = {0.06f, 0.22f, 0.38f, 0.55f};
  static constexpr Chaso::Vector4 kRock = {0.16f, 0.14f, 0.13f, 0.95f};
  static constexpr Chaso::Vector4 kRockEdge = {0.42f, 0.37f, 0.32f, 1.0f};
  // 浜辺の色
  static constexpr Chaso::Vector4 kSand = {0.86f, 0.75f, 0.53f, 1.0f};        ///< 乾いた砂
  static constexpr Chaso::Vector4 kSandDeep = {0.68f, 0.56f, 0.37f, 1.0f};    ///< 深い層の砂
  static constexpr Chaso::Vector4 kSandWet = {0.62f, 0.52f, 0.36f, 0.85f};    ///< 波に濡れた砂
  static constexpr Chaso::Vector4 kSandLight = {1.0f, 0.93f, 0.74f, 1.0f};    ///< 砂の縁・太陽・浜辺の光輪
  static constexpr Chaso::Vector4 kSandDeepInk = {0.40f, 0.31f, 0.18f, 1.0f}; ///< 砂の上に置く文字
  static constexpr Chaso::Vector4 kShoreFilm = {0.45f, 0.75f, 0.85f, 0.55f};  ///< 砂に寄せる水の膜
  static constexpr Chaso::Vector4 kShoreSelected = {0.62f, 0.47f, 0.24f, 0.96f}; ///< 選択中の浜辺の丸の中
  static constexpr Chaso::Vector4 kInfoSand = {0.50f, 0.42f, 0.29f, 1.0f}; ///< 情報パネルの砂（文字が読める濃さ）
  static constexpr Chaso::Vector4 kInfoSea = {0.16f, 0.40f, 0.50f, 1.0f};  ///< 情報パネル上端の海
  static constexpr float kDeepDepth = 26.0f; ///< 砂の表面から深い層までの厚み
  static constexpr float kWetDepth = 5.0f;   ///< 濡れた砂の厚み

  /// @brief 基準座標を実画面座標へ変換するための倍率とオフセット（UiLayout.h）
  using Layout = UiLayout::Layout;
  Layout L_;

  /// @brief 基準座標の X / Y を実画面座標へ変換する
  /// @param x 基準座標の X（Y は y）
  /// @return 実画面座標
  float X(float x) const { return L_.ox + x * L_.s; }
  float Y(float y) const { return L_.oy + y * L_.s; }
  /// @brief 基準座標系の長さを実画面の長さへ変換する
  /// @param v 基準座標系での長さ
  /// @return 実画面での長さ
  float S(float v) const { return v * L_.s; }
  /// @brief 基準座標の点を実画面座標の点へ変換する
  /// @param x 基準座標の X
  /// @param y 基準座標の Y
  /// @return 実画面座標の点
  Chaso::Vector2 P(float x, float y) const { return {X(x), Y(y)}; }

  /// @brief 面 i の丸の中心（基準座標）を求める
  /// @param i 面の番号（0 始まり）
  /// @return 丸の中心。X は kFirstStageX〜kLastStageX を等間隔、Y は水上なら kAboveY、水中なら kBelowY。
  ///         kShoreIndex なら浜辺の丸の位置
  Chaso::Vector2 NodePos(int i) const {
    if (i == kShoreIndex) return {kShoreNodeX, kShoreNodeY};
    const float span = kLastStageX - kFirstStageX;
    const float x = kFirstStageX + span * static_cast<float>(i) / (StageProgress::kStageCount - 1);
    const float y = StageProgress::Info(i).underwater ? kBelowY : kAboveY;
    return {x, y};
  }

  /// @brief 選べる項目か（浜辺は常に選べる。面は解放済みなら選べる）
  /// @param i 項目の番号（kShoreIndex または面の番号）
  /// @return 選べるなら true
  static bool IsSelectable(int i) {
    if (i == kShoreIndex) return true;
    return i >= 0 && i < StageProgress::kStageCount && StageProgress::Get().IsUnlocked(i);
  }

  /// @brief 砂浜の表面の高さ（基準座標の Y）を求める
  /// @param x 基準座標の X
  /// @return 砂の表面の Y。海図の左端で水面より kBeachRise 上、波打ち際で水面、そこから海底へ下る
  float SandY(float x) const {
    const float l = kChartL + 12.0f, b = kChartB - 12.0f;
    if (x <= kShoreLineX) {
      const float u = std::clamp((x - l) / (kShoreLineX - l), 0.0f, 1.0f);
      // 浜の上はゆるく盛り上がらせる（直線だと坂に見えるので、u の 2 乗寄りにする）
      return kSurfaceY - kBeachRise * (1.0f - u * u) + 1.5f * std::sin(x * 0.09f);
    }
    const float u = std::clamp((x - kShoreLineX) / kShelfW, 0.0f, 1.0f);
    return kSurfaceY + (b - kSurfaceY) * (u * u * (3.0f - 2.0f * u));
  }

  /// @brief 右下に 1px 程度ずらした影付きで文字列を描く
  /// @param font フォントハンドル（負なら何もしない）
  /// @param text 描く文字列（空なら何もしない）
  /// @param x 描画位置の X（実画面座標）
  /// @param y 描画位置の Y（実画面座標。文字の上端）
  /// @param color 文字色（影の濃さもこの不透明度に比例する）
  /// @param align 横方向のそろえ
  /// @param scale ロードしたサイズに対する倍率
  void Text(int font, const std::string &text, float x, float y, const Chaso::Vector4 &color,
            Chaso::TextAlign align = Chaso::TextAlign::Left, float scale = 1.0f) const {
    if (font < 0 || text.empty()) return;
    const float sc = scale * L_.fs;
    const float sh = (std::max)(1.0f, S(1.0f));
    UiString(font, text, {x + sh, y + sh}, {0.0f, 0.02f, 0.05f, 0.55f * color.w}, sc, align);
    UiString(font, text, {x, y}, color, sc, align);
  }
  /// @brief フォントの 1 行の高さ（実画面座標）を求める
  /// @param font フォントハンドル
  /// @param scale ロードしたサイズに対する倍率
  /// @return 行の高さ。フォントが無ければ kLabelPx を基準にした概算値
  float LineH(int font, float scale = 1.0f) const {
    return (font >= 0) ? Chaso::GetFontLineHeight(font, scale * L_.fs) : S(kLabelPx) * scale;
  }
  /// @brief 文字列の描画幅（実画面座標）を求める
  /// @param font フォントハンドル
  /// @param text 測る文字列
  /// @param scale ロードしたサイズに対する倍率
  /// @return 描画幅。フォントが無ければ 0
  float TextW(int font, const std::string &text, float scale = 1.0f) const {
    return (font >= 0) ? Chaso::MeasureString(font, text, scale * L_.fs).x : 0.0f;
  }

  // ------------------------------------------------------------------
  // 描画
  // ------------------------------------------------------------------

  /// @brief パネルの下地・内側の細枠・四隅の L 字飾りを描く
  /// @param l 左端（基準座標）
  /// @param t 上端（基準座標）
  /// @param r 右端（基準座標）
  /// @param b 下端（基準座標）
  void DrawFrame(float l, float t, float r, float b) const {
    const Chaso::Vector2 tl = P(l, t), br = P(r, b);
    UiBox(tl, br, panelColor_);
    const float in1 = S(6.0f);
    UiBox({tl.x + in1, tl.y + in1}, {br.x - in1, br.y - in1}, UiLayout::WithAlpha(kInk, 0.4f), Chaso::kWire);
    // 四隅に長さ arm の L 字をアクセント色で描く（左上・右上・左下・右下の順に 2 本ずつ）
    const float arm = S(22.0f), th = (std::max)(1.0f, S(2.0f)), o = S(2.0f);
    const Chaso::Vector4 c = UiLayout::WithAlpha(accentColor_, 0.9f);
    UiLine({tl.x + o, tl.y + o}, {tl.x + o + arm, tl.y + o}, c, th);
    UiLine({tl.x + o, tl.y + o}, {tl.x + o, tl.y + o + arm}, c, th);
    UiLine({br.x - o, tl.y + o}, {br.x - o - arm, tl.y + o}, c, th);
    UiLine({br.x - o, tl.y + o}, {br.x - o, tl.y + o + arm}, c, th);
    UiLine({tl.x + o, br.y - o}, {tl.x + o + arm, br.y - o}, c, th);
    UiLine({tl.x + o, br.y - o}, {tl.x + o, br.y - o - arm}, c, th);
    UiLine({br.x - o, br.y - o}, {br.x - o - arm, br.y - o}, c, th);
    UiLine({br.x - o, br.y - o}, {br.x - o, br.y - o - arm}, c, th);
  }

  /// @brief 画面上部の見出し（タイトル・左右の飾り線・副題）を描く
  void DrawHeading() const {
    const float cx = X(kDesignW * 0.5f);
    const float top = Y(30.0f);
    const float hh = LineH(headingFont_);
    Text(headingFont_, titleText_, cx, top, kInk, Chaso::TextAlign::Center);
    // タイトルの左右に、文字から 28px 離して先端に点の付いた飾り線を引く
    const float halfW = TextW(headingFont_, titleText_) * 0.5f + S(28.0f);
    const float ruleY = top + hh * 0.56f, ruleLen = S(150.0f), th = (std::max)(1.0f, S(1.0f));
    UiLine({cx - halfW - ruleLen, ruleY}, {cx - halfW, ruleY}, UiLayout::WithAlpha(kInk, 0.5f), th);
    UiLine({cx + halfW, ruleY}, {cx + halfW + ruleLen, ruleY}, UiLayout::WithAlpha(kInk, 0.5f), th);
    UiCircle({cx - halfW - ruleLen, ruleY}, S(2.5f), UiLayout::WithAlpha(kInk, 0.6f));
    UiCircle({cx + halfW + ruleLen, ruleY}, S(2.5f), UiLayout::WithAlpha(kInk, 0.6f));
    Text(labelFont_, subtitleText_, cx, top + hh - S(2.0f), UiLayout::WithAlpha(kMuted, 0.85f), Chaso::TextAlign::Center,
         0.75f);
  }

  /// @brief 海図パネル（水面・海中・洞窟・航路・各面の丸）を描く
  void DrawChart() const {
    DrawFrame(kChartL, kChartT, kChartR, kChartB);
    const float pad = 12.0f;
    const float l = kChartL + pad, r = kChartR - pad, b = kChartB - pad;

    // 海中（波打ち際から右、水面より下を薄い藍で塗る）
    UiBox(P(kShoreLineX, kSurfaceY), P(r, b), kSea);

    // 浜辺（左端の砂浜の断面と飾り）。海の後に描き、水中へ続く海底の砂は藍の上に出す（地面は水で染めない）
    DrawShore();

    // 洞窟（面 2〜4 を岩の天井・床・左右の口で囲む）
    DrawCave();

    // 水面の線（ゆっくり揺れる波線。波打ち際から右）
    {
      const int seg = 64;
      const float th = (std::max)(1.0f, S(2.0f));
      const float sl = kShoreLineX;
      for (int k = 0; k < seg; ++k) {
        const float x0 = sl + (r - sl) * k / seg, x1 = sl + (r - sl) * (k + 1) / seg;
        const float y0 = kSurfaceY + 2.0f * std::sin(x0 * 0.05f + time_ * 1.6f);
        const float y1 = kSurfaceY + 2.0f * std::sin(x1 * 0.05f + time_ * 1.6f);
        UiLine(P(x0, y0), P(x1, y1), UiLayout::WithAlpha(accentColor_, 0.75f), th);
      }
      Text(labelFont_, "水面", X(kShoreLineX + 8.0f), Y(kSurfaceY - 26.0f), UiLayout::WithAlpha(kMuted, 0.8f),
           Chaso::TextAlign::Left, 0.75f);
      // 「海中」は水面のすぐ下（左下は砂浜の断面なので、第 1 面の右に置く）
      Text(labelFont_, "海中", X(kFirstStageX + 40.0f), Y(kSurfaceY + 8.0f), UiLayout::WithAlpha(kMuted, 0.6f),
           Chaso::TextAlign::Left, 0.75f);
    }

    // 航路（丸どうしを結ぶ）。クリア済みの面から出る区間は浅葱、それ以外は鼠の破線
    const StageProgress &prog = StageProgress::Get();
    for (int i = 0; i + 1 < StageProgress::kStageCount; ++i) {
      const Chaso::Vector2 a = NodePos(i), c = NodePos(i + 1);
      const bool done = prog.IsCleared(i);
      const float th = (std::max)(1.0f, S(done ? 4.0f : 2.0f));
      if (done) {
        UiLine(P(a.x, a.y), P(c.x, c.y), accentColor_, th);
      } else {
        const int dashes = 10;
        for (int k = 0; k < dashes; k += 2) {
          const float t0 = static_cast<float>(k) / dashes, t1 = static_cast<float>(k + 1) / dashes;
          UiLine(P(a.x + (c.x - a.x) * t0, a.y + (c.y - a.y) * t0),
                 P(a.x + (c.x - a.x) * t1, a.y + (c.y - a.y) * t1), UiLayout::WithAlpha(kDim, 0.9f), th);
        }
      }
    }

    // 各面の丸（pulse は kPulsePeriod 秒周期で 0〜1 を往復する明滅量）
    const float pulse = 0.5f + 0.5f * std::sin(time_ * (6.28318530718f / kPulsePeriod));
    for (int i = 0; i < StageProgress::kStageCount; ++i) {
      Chaso::Vector2 c = NodePos(i);
      const bool sel = (i == selected_);
      const bool unlocked = prog.IsUnlocked(i);
      const bool cleared = prog.IsCleared(i);
      // 選択中は少し大きく、選び直した直後は弾ませ、未解放へ進もうとしたときは横に揺らす
      float rad = kNodeR * (sel ? (1.0f + 0.08f * bump_) : 0.82f);
      if (sel && shake_ > 0.0f) c.x += std::sin(shake_ * 40.0f) * 5.0f * shake_;

      // 選択中の光輪・新しく解放された面の金の輪・丸の外周と中身
      if (sel) {
        UiCircle(P(c.x, c.y), S(rad + 9.0f + 3.0f * pulse), UiLayout::WithAlpha(accentColor_, 0.25f + 0.2f * pulse));
      }
      if (i == highlight_) {
        UiCircle(P(c.x, c.y), S(rad + 16.0f + 6.0f * pulse), UiLayout::WithAlpha(kGold, 0.2f * pulse), Chaso::kWire);
      }
      UiCircle(P(c.x, c.y), S(rad), unlocked ? kInk : UiLayout::WithAlpha(kDim, 0.9f));
      UiCircle(P(c.x, c.y), S(rad - 3.5f),
               unlocked ? (sel ? selectedColor_ : Chaso::Vector4{panelColor_.x, panelColor_.y, panelColor_.z, 1.0f})
                        : Chaso::Vector4{0.08f, 0.09f, 0.11f, 1.0f});

      // 解放済みなら面の番号、未解放なら錠前
      if (unlocked) {
        const std::string num = std::to_string(i + 1);
        Text(nodeFont_, num, X(c.x), Y(c.y) - LineH(nodeFont_) * 0.5f, sel ? kInk : kMuted,
             Chaso::TextAlign::Center);
      } else {
        DrawLock(c);
      }
      // クリア印（右上の金の小丸）
      if (cleared) {
        UiCircle(P(c.x + rad * 0.72f, c.y - rad * 0.72f), S(7.0f), kGold);
        UiCircle(P(c.x + rad * 0.72f, c.y - rad * 0.72f), S(3.0f), UiLayout::WithAlpha(panelColor_, 1.0f));
      }
      // 名前（水上は丸の上、水中は丸の下）
      const StageProgress::StageInfo &info = StageProgress::Info(i);
      const float ny = info.underwater ? (c.y + kNodeR + 12.0f) : (c.y - kNodeR - 12.0f - kLabelPx);
      Text(labelFont_, unlocked ? info.title : "???", X(c.x), Y(ny),
           UiLayout::WithAlpha(sel ? kInk : kMuted, unlocked ? 1.0f : 0.6f), Chaso::TextAlign::Center, 0.85f);
    }

    // 浜辺の丸（設定・操作説明）
    DrawShoreNode(pulse);
  }

  /// @brief 海図の左端に浜辺（砂浜の断面・波打ち際の泡・パラソル・貝殻・太陽）を描く
  void DrawShore() const {
    const float l = kChartL + 12.0f, b = kChartB - 12.0f;
    const float xEnd = kShoreLineX + kShelfW;

    // 太陽
    UiCircle(P(kShoreLineX - 22.0f, kChartT + 44.0f), S(20.0f), UiLayout::WithAlpha(kSandLight, 0.10f));
    UiCircle(P(kShoreLineX - 22.0f, kChartT + 44.0f), S(11.0f), UiLayout::WithAlpha(kSandLight, 0.75f));

    // 砂の断面：表面の線（SandY）から海図の下端までを細い台形の帯で埋める。
    // 帯どうしの継ぎ目が線に見えないよう、塗りはアンチエイリアス無し（feather = 0）で隙間なく並べる。
    // 表面から kDeepDepth より下は一段濃い砂（地層）にする。色は不透明にして重なりの濃淡を出さない
    const int seg = 48;
    auto quad = [&](float x0, float t0, float x1, float t1, float bottom, const Chaso::Vector4 &col) {
      UiTriangle(P(x0, t0), P(x1, t1), P(x1, bottom), col, Chaso::kFill, 0.0f);
      UiTriangle(P(x0, t0), P(x1, bottom), P(x0, bottom), col, Chaso::kFill, 0.0f);
    };
    for (int k = 0; k < seg; ++k) {
      const float x0 = l + (xEnd - l) * k / seg, x1 = l + (xEnd - l) * (k + 1) / seg;
      const float y0 = SandY(x0), y1 = SandY(x1);
      quad(x0, y0, x1, y1, b, kSand);
      quad(x0, (std::min)(y0 + kDeepDepth, b), x1, (std::min)(y1 + kDeepDepth, b), b, kSandDeep);
    }
    // 表面の縁取り（明るい線）
    const float edge = (std::max)(1.0f, S(1.5f));
    for (int k = 0; k < seg; ++k) {
      const float x0 = l + (xEnd - l) * k / seg, x1 = l + (xEnd - l) * (k + 1) / seg;
      UiLine(P(x0, SandY(x0)), P(x1, SandY(x1)), UiLayout::WithAlpha(kSandLight, 0.8f), edge);
    }

    // 波打ち際：寄せては返す水の膜と泡の線（wash は 0〜1 で寄せる量）
    const float wash = 0.5f + 0.5f * std::sin(time_ * 1.3f);
    const float reach = 14.0f + 22.0f * wash; // 波打ち際からどこまで砂を濡らすか
    {
      const int wseg = 8;
      const float th = (std::max)(1.0f, S(2.0f));
      for (int k = 0; k < wseg; ++k) {
        const float x0 = kShoreLineX - reach * (1.0f - static_cast<float>(k) / wseg);
        const float x1 = kShoreLineX - reach * (1.0f - static_cast<float>(k + 1) / wseg);
        // 水の膜（砂の表面の上に薄く乗る）と、その下の濡れて濃くなった砂
        const float y0 = SandY(x0), y1 = SandY(x1);
        UiTriangle(P(x0, y0), P(x1, y1), P(x1, y1 + kWetDepth), kSandWet);
        UiTriangle(P(x0, y0), P(x1, y1 + kWetDepth), P(x0, y0 + kWetDepth), kSandWet);
        UiTriangle(P(x0, y0 - 3.0f), P(x1, y1 - 3.0f), P(x1, y1), kShoreFilm);
        UiTriangle(P(x0, y0 - 3.0f), P(x1, y1), P(x0, y0), kShoreFilm);
        UiLine(P(x0, SandY(x0) - 0.5f), P(x1, SandY(x1) - 0.5f), UiLayout::WithAlpha(kInk, 0.55f + 0.3f * wash), th);
      }
      // 泡の先端
      const float fx = kShoreLineX - reach;
      UiCircle(P(fx, SandY(fx) - 1.0f), S(2.5f), UiLayout::WithAlpha(kInk, 0.85f));
    }

    // パラソル（支柱と、朱と生成りの縞の傘）
    {
      const float px = l + 34.0f, base = SandY(px), top = base - 46.0f;
      UiLine(P(px, base), P(px, top), UiLayout::WithAlpha(kInk, 0.9f), (std::max)(1.0f, S(2.0f)));
      const int ribs = 6;
      const float rw = 30.0f, rh = 14.0f;
      for (int k = 0; k < ribs; ++k) {
        const float a0 = 3.14159265f * (1.0f + static_cast<float>(k) / ribs);
        const float a1 = 3.14159265f * (1.0f + static_cast<float>(k + 1) / ribs);
        UiTriangle(P(px, top + 4.0f), P(px + rw * std::cos(a0), top + 4.0f + rh * std::sin(a0)),
                   P(px + rw * std::cos(a1), top + 4.0f + rh * std::sin(a1)), (k % 2 == 0) ? kShu : kInk);
      }
      UiCircle(P(px, top - rh + 3.0f), S(2.5f), kInk);
      // 足もとの影
      UiBox(P(px - 22.0f, base - 1.0f), P(px + 22.0f, base + 2.0f), {0.0f, 0.0f, 0.0f, 0.15f});
    }

    // 貝殻と足あと
    UiCircle(P(l + 128.0f, SandY(l + 128.0f) + 1.0f), S(3.5f), {0.98f, 0.86f, 0.82f, 0.95f});
    UiCircle(P(kShoreLineX - 50.0f, SandY(kShoreLineX - 50.0f) + 1.0f), S(2.8f), {0.95f, 0.92f, 0.86f, 0.9f});
    for (int k = 0; k < 4; ++k) {
      const float fx = l + 70.0f + 22.0f * k;
      const float fy = SandY(fx) + 4.0f + ((k % 2 == 0) ? 0.0f : 3.0f);
      UiCircle(P(fx, fy), S(2.0f), UiLayout::WithAlpha(kSandDeep, 0.9f));
    }

    // 断面の「砂浜」の文字
    Text(labelFont_, "砂浜", X(l + 10.0f), Y(b - 26.0f), UiLayout::WithAlpha(kSandDeepInk, 0.9f), Chaso::TextAlign::Left, 0.75f);
  }

  /// @brief 浜辺の丸（選択中の光輪・歯車の印・名前）を描く
  /// @param pulse 明滅量（0〜1）
  void DrawShoreNode(float pulse) const {
    const Chaso::Vector2 c = NodePos(kShoreIndex);
    const bool sel = (selected_ == kShoreIndex);
    const float rad = kNodeR * (sel ? (1.0f + 0.08f * bump_) : 0.82f);
    if (sel) {
      UiCircle(P(c.x, c.y), S(rad + 9.0f + 3.0f * pulse), UiLayout::WithAlpha(kSandLight, 0.25f + 0.2f * pulse));
    }
    UiCircle(P(c.x, c.y), S(rad), kInk);
    const Chaso::Vector4 fill = sel ? kShoreSelected : Chaso::Vector4{panelColor_.x, panelColor_.y, panelColor_.z, 1.0f};
    UiCircle(P(c.x, c.y), S(rad - 3.5f), fill);

    // 歯車（8 本の歯・本体・軸穴）。選択中はゆっくり回す
    const Chaso::Vector4 ink = sel ? kInk : kMuted;
    const float spin = sel ? time_ * 0.8f : 0.0f;
    // 歯は中心から外へ向いた台形（根元 r0・幅 w0、先 r1・幅 w1）
    const float r0 = 6.0f, r1 = 12.0f, w0 = 3.2f, w1 = 2.2f;
    for (int k = 0; k < 8; ++k) {
      const float a = spin + 6.28318530718f * k / 8.0f;
      const float ca = std::cos(a), sa = std::sin(a); // 歯の向き
      const float nx = -sa, ny = ca;                  // 歯の幅の向き
      const Chaso::Vector2 p0 = P(c.x + ca * r0 + nx * w0, c.y + sa * r0 + ny * w0);
      const Chaso::Vector2 p1 = P(c.x + ca * r1 + nx * w1, c.y + sa * r1 + ny * w1);
      const Chaso::Vector2 p2 = P(c.x + ca * r1 - nx * w1, c.y + sa * r1 - ny * w1);
      const Chaso::Vector2 p3 = P(c.x + ca * r0 - nx * w0, c.y + sa * r0 - ny * w0);
      UiTriangle(p0, p1, p2, ink);
      UiTriangle(p0, p2, p3, ink);
    }
    UiCircle(P(c.x, c.y), S(9.0f), ink);
    UiCircle(P(c.x, c.y), S(3.5f), fill);

    // 名前（丸の上）
    Text(labelFont_, "浜辺", X(c.x), Y(c.y - kNodeR - 12.0f - kLabelPx), sel ? kInk : kMuted, Chaso::TextAlign::Center,
         0.85f);
  }

  /// @brief 面 2〜4 を囲む洞窟（岩の天井・床と、左右の口）を描く
  /// @note 範囲は StageInfo の cave が立っている最初と最後の面から決める（無ければ描かない）
  void DrawCave() const {
    int first = -1, last = -1;
    for (int i = 0; i < StageProgress::kStageCount; ++i) {
      if (!StageProgress::Info(i).cave) continue;
      if (first < 0) first = i;
      last = i;
    }
    if (first < 0) return;
    const float x0 = NodePos(first).x - 78.0f, x1 = NodePos(last).x + 78.0f;
    const float edge = (std::max)(1.0f, S(1.0f));

    // 洞窟の中は少し暗く
    UiBox(P(x0, kRoofBase), P(x1, kFloorBase), {0.0f, 0.0f, 0.0f, 0.28f});

    // 天井と床の帯
    UiBox(P(x0, kRoofT), P(x1, kRoofBase), kRock);
    UiBox(P(x0, kFloorBase), P(x1, kFloorB), kRock);

    // ギザギザの牙（天井は下向き、床は上向き）。長さは sin / cos で不揃いにし、最大 kToothMax の 40〜100%
    const int teeth = 18;
    const float w = (x1 - x0) / teeth;
    for (int k = 0; k < teeth; ++k) {
      const float a = x0 + w * k, c = a + w, m = (a + c) * 0.5f;
      const float drop = kToothMax * (0.4f + 0.6f * std::fabs(std::sin(k * 2.3f)));
      UiTriangle(P(a, kRoofBase), P(m, kRoofBase + drop), P(c, kRoofBase), kRock);
      UiLine(P(a, kRoofBase), P(m, kRoofBase + drop), UiLayout::WithAlpha(kRockEdge, 0.7f), edge);
      UiLine(P(m, kRoofBase + drop), P(c, kRoofBase), UiLayout::WithAlpha(kRockEdge, 0.7f), edge);
      const float rise = kToothMax * (0.4f + 0.6f * std::fabs(std::cos(k * 1.7f)));
      UiTriangle(P(a, kFloorBase), P(c, kFloorBase), P(m, kFloorBase - rise), kRock);
      UiLine(P(a, kFloorBase), P(m, kFloorBase - rise), UiLayout::WithAlpha(kRockEdge, 0.7f), edge);
      UiLine(P(m, kFloorBase - rise), P(c, kFloorBase), UiLayout::WithAlpha(kRockEdge, 0.7f), edge);
    }

    // 口（左右の縁）
    const float th = (std::max)(1.0f, S(2.0f));
    UiLine(P(x0, kRoofT), P(x0, kRoofBase), UiLayout::WithAlpha(kRockEdge, 0.9f), th);
    UiLine(P(x1, kRoofT), P(x1, kRoofBase), UiLayout::WithAlpha(kRockEdge, 0.9f), th);
    UiLine(P(x0, kFloorBase), P(x0, kFloorB), UiLayout::WithAlpha(kRockEdge, 0.9f), th);
    UiLine(P(x1, kFloorBase), P(x1, kFloorB), UiLayout::WithAlpha(kRockEdge, 0.9f), th);

    // 「洞窟」の文字は天井の岩の帯の中に置く（面の名前の列とは別の段）
    const float labelScale = 0.75f;
    const float ly = Y((kRoofT + kRoofBase) * 0.5f) - LineH(labelFont_, labelScale) * 0.5f;
    Text(labelFont_, "洞窟  CAVE", X((x0 + x1) * 0.5f), ly, UiLayout::WithAlpha(kMuted, 0.9f), Chaso::TextAlign::Center,
         labelScale);
  }

  /// @brief 未解放の面の丸の中に錠前（本体の箱・つる・鍵穴）を描く
  /// @param c 丸の中心（基準座標）
  void DrawLock(const Chaso::Vector2 &c) const {
    const Chaso::Vector4 col = UiLayout::WithAlpha(kDim, 1.0f);
    const float bw = 11.0f, bh = 9.0f;
    UiBox(P(c.x - bw, c.y - 1.0f), P(c.x + bw, c.y - 1.0f + bh * 2.0f), col);
    UiCircle(P(c.x, c.y - 1.0f), S(8.0f), col, Chaso::kWire);
    UiCircle(P(c.x, c.y + 7.0f), S(2.5f), {0.08f, 0.09f, 0.11f, 1.0f});
  }

  /// @brief 下段の情報パネル（選択中の面の番号・名前・環境・状態・最高得点）を描く
  void DrawInfo() const {
    if (selected_ == kShoreIndex) {
      DrawShoreInfo();
      return;
    }
    DrawFrame(kInfoL, kInfoT, kInfoR, kInfoB);
    const StageProgress &prog = StageProgress::Get();
    const StageProgress::StageInfo &info = StageProgress::Info(selected_);
    const bool unlocked = prog.IsUnlocked(selected_);
    const float left = X(kInfoL + 44.0f), right = X(kInfoR - 44.0f);

    // 第 N 面
    const std::string num = "第" + std::to_string(selected_ + 1) + "面";
    Text(labelFont_, num, left, Y(kInfoT + 22.0f), accentColor_);

    // 名前 ＋ 欧文
    const float nameY = Y(kInfoT + 50.0f);
    Text(nameFont_, unlocked ? info.title : "未解放の海域", left, nameY, unlocked ? kInk : kDim);
    const float nameW = TextW(nameFont_, unlocked ? info.title : "未解放の海域");
    Text(labelFont_, unlocked ? info.subtitle : "LOCKED", left + nameW + S(16.0f),
         nameY + LineH(nameFont_) - LineH(labelFont_) - S(6.0f), UiLayout::WithAlpha(kMuted, 0.8f));

    // 環境タグ（水上／水中・外洋／洞窟）
    {
      float tx = left;
      const float ty = Y(kInfoT + 112.0f);
      // 枠付きの札を 1 つ描き、次の札の X（tx）を右へ進めるヘルパー
      auto tag = [&](const std::string &label, const Chaso::Vector4 &col) {
        const float w = TextW(labelFont_, label, 0.85f) + S(24.0f);
        const float h = LineH(labelFont_, 0.85f) + S(8.0f);
        UiBox({tx, ty}, {tx + w, ty + h}, UiLayout::WithAlpha(col, 0.25f));
        UiBox({tx, ty}, {tx + w, ty + h}, UiLayout::WithAlpha(col, 0.9f), Chaso::kWire);
        Text(labelFont_, label, tx + w * 0.5f, ty + S(4.0f), kInk, Chaso::TextAlign::Center, 0.85f);
        tx += w + S(12.0f);
      };
      // 水上／水中・外洋／洞窟は面の途中で入れ替わることがあるので、StageInfo の文言をそのまま出す
      tag(info.waterText, info.underwater ? Chaso::Vector4{0.20f, 0.45f, 0.85f, 1.0f}
                                          : Chaso::Vector4{0.42f, 0.76f, 0.88f, 1.0f});
      tag(info.placeText, info.cave ? kRockEdge : Chaso::Vector4{0.55f, 0.75f, 0.55f, 1.0f});
    }

    // 右側：状態と最高得点
    const float ry = Y(kInfoT + 26.0f);
    if (!unlocked) {
      const std::string need = "第" + std::to_string(selected_) + "面をクリアで解放";
      Text(labelFont_, need, right, ry, UiLayout::WithAlpha(kShu, 0.95f), Chaso::TextAlign::Right);
    } else if (prog.IsCleared(selected_)) {
      Text(labelFont_, "踏破済み", right, ry, kGold, Chaso::TextAlign::Right);
      Text(labelFont_, "最高得点", right, Y(kInfoT + 70.0f), kMuted, Chaso::TextAlign::Right, 0.85f);
      Text(nameFont_, std::to_string(prog.BestScore(selected_)), right, Y(kInfoT + 96.0f), kInk,
           Chaso::TextAlign::Right);
    } else {
      Text(labelFont_, "未踏破", right, ry, kMuted, Chaso::TextAlign::Right);
    }
  }

  /// @brief 浜辺を選んでいるときの情報パネル（背景を砂浜にし、設定・操作説明の案内を出す）を描く
  void DrawShoreInfo() const {
    DrawFrame(kInfoL, kInfoT, kInfoR, kInfoB);
    const float inL = kInfoL + 7.0f, inR = kInfoR - 7.0f, inT = kInfoT + 7.0f, inB = kInfoB - 7.0f;

    // 背景：上の細い帯が海、その下が砂浜。境目は寄せては返す波（泡の線）
    const float wash = 0.5f + 0.5f * std::sin(time_ * 1.3f);
    const float shoreY = inT + 16.0f + 6.0f * wash;
    // 砂（全面）→ 海（上から波の線まで）の順に不透明で塗る（帯の継ぎ目に濃淡が出ないように）
    UiBox(P(inL, inT), P(inR, inB), kInfoSand);
    {
      const int seg = 40;
      const float th = (std::max)(1.0f, S(2.0f));
      for (int k = 0; k < seg; ++k) {
        const float x0 = inL + (inR - inL) * k / seg, x1 = inL + (inR - inL) * (k + 1) / seg;
        const float y0 = shoreY + 3.0f * std::sin(x0 * 0.03f + time_ * 1.1f);
        const float y1 = shoreY + 3.0f * std::sin(x1 * 0.03f + time_ * 1.1f);
        UiTriangle(P(x0, inT), P(x1, inT), P(x1, y1), kInfoSea, Chaso::kFill, 0.0f);
        UiTriangle(P(x0, inT), P(x1, y1), P(x0, y0), kInfoSea, Chaso::kFill, 0.0f);
        // 泡の線
        UiLine(P(x0, y0), P(x1, y1), UiLayout::WithAlpha(kInk, 0.6f + 0.3f * wash), th);
      }
    }
    // 砂粒（位置は番号から決まる擬似乱数。毎フレーム同じ並び）
    for (int i = 0; i < 70; ++i) {
      const float h1 = std::fabs(std::fmod(std::sin(i * 12.9898f) * 43758.5453f, 1.0f));
      const float h2 = std::fabs(std::fmod(std::sin(i * 78.233f) * 12345.678f, 1.0f));
      const float gx = inL + 8.0f + (inR - inL - 16.0f) * h1;
      const float gy = inT + 40.0f + (inB - inT - 48.0f) * h2;
      UiCircle(P(gx, gy), S(1.0f + 1.2f * h2), UiLayout::WithAlpha((i % 3 == 0) ? kSandLight : kSandDeepInk, 0.35f));
    }

    const float left = X(kInfoL + 44.0f), right = X(kInfoR - 44.0f);
    Text(labelFont_, "浜辺", left, Y(kInfoT + 34.0f), kSandLight);

    // 名前 ＋ 欧文
    const float nameY = Y(kInfoT + 60.0f);
    const char *name = "設定・操作説明";
    Text(nameFont_, name, left, nameY, kInk);
    Text(labelFont_, "SETTINGS & HOW TO PLAY", left + TextW(nameFont_, name) + S(16.0f),
         nameY + LineH(nameFont_) - LineH(labelFont_) - S(6.0f), UiLayout::WithAlpha(kInk, 0.75f));

    // 中身の札（操作説明 / 設定 / キー設定）
    {
      float tx = left;
      const float ty = Y(kInfoT + 118.0f);
      auto tag = [&](const std::string &label) {
        const float w = TextW(labelFont_, label, 0.85f) + S(24.0f);
        const float h = LineH(labelFont_, 0.85f) + S(8.0f);
        UiBox({tx, ty}, {tx + w, ty + h}, UiLayout::WithAlpha(kSandDeepInk, 0.45f));
        UiBox({tx, ty}, {tx + w, ty + h}, UiLayout::WithAlpha(kSandLight, 0.9f), Chaso::kWire);
        Text(labelFont_, label, tx + w * 0.5f, ty + S(4.0f), kInk, Chaso::TextAlign::Center, 0.85f);
        tx += w + S(12.0f);
      };
      tag("操作説明");
      tag("設定（感度・視野角・音量）");
      tag("キー設定");
    }

    // 右側：開き方
    Text(labelFont_, "決定で浜辺へ", right, Y(kInfoT + 36.0f), kSandLight, Chaso::TextAlign::Right);
  }

  /// @brief 画面下部に操作説明を描く
  void DrawHint() const {
    const char *text = (selected_ == kShoreIndex) ? "←→ 選択　　SPACE / Enter 浜辺へ　　ESC タイトルへ"
                                                  : "←→ 選択　　SPACE / Enter 出航　　ESC タイトルへ";
    Text(labelFont_, text, X(kDesignW * 0.5f), Y(kInfoB + 30.0f), UiLayout::WithAlpha(kMuted, 0.85f),
         Chaso::TextAlign::Center, 0.85f);
  }

  // ------------------------------------------------------------------
  // 入力
  // ------------------------------------------------------------------

  /// @brief キーボード・ゲームパッド・マウスの入力から選択の移動、出航、タイトルへ戻るを処理する
  /// @param machine 遷移を予約するステートマシン（出航・戻るを決めたら次の状態を予約する）
  void HandleInput(StateMachine<StageSelectScript> &machine) {
    Chaso::SceneContext *ctx = GetSceneContext();
    if (!ctx || !ctx->input) return;
    Chaso::Input *in = ctx->input;

    // アクションを「決定 / 戻る / 左右移動」にまとめる（スティックも倒した瞬間だけ 1 面動く）
    bool confirm = GameInput::Triggered(GameInput::kConfirm);
    const bool back = GameInput::Triggered(GameInput::kBack);
    int move = GameInput::TriggeredAxis(GameInput::kMenuLeft, GameInput::kMenuRight);

    // マウス：動かしたときだけホバーで選択を移す
    float mx = lastMouseX_, my = lastMouseY_;
    in->GetGameMousePosition(mx, my);
    const bool mouseMoved = (std::fabs(mx - lastMouseX_) > 0.5f || std::fabs(my - lastMouseY_) > 0.5f);
    lastMouseX_ = mx;
    lastMouseY_ = my;
    const int hovered = HitTestNodes(mx, my);
    const StageProgress &prog = StageProgress::Get();
    if (mouseMoved && hovered != kNoNode && hovered != selected_ && IsSelectable(hovered)) {
      SetSelected(hovered);
      move = 0;
    }
    // クリックは解放済みならその面で出航（浜辺ならメニューを開く）、未解放なら揺らして知らせる
    if (in->IsMouseTrigger(0) && hovered != kNoNode) {
      if (IsSelectable(hovered)) {
        SetSelected(hovered);
        confirm = true;
      } else {
        shake_ = 1.0f;
      }
    }

    if (move != 0) {
      // 左端は浜辺（kShoreIndex = -1）、右端は最終面
      const int next = std::clamp(selected_ + move, kShoreIndex, StageProgress::kStageCount - 1);
      if (next != selected_) {
        if (IsSelectable(next)) SetSelected(next);
        else shake_ = 1.0f; // 未解放の面へは進めない
      }
    }

    if (ctx && !ctx->IsPlaying()) return; // 編集モードでは遷移しない

    if (back) {
      // 遷移表の演出が "dive" なら、出航と同じく UI を消して水へ飛び込んでから戻る
      // （Title 側は Dive 遷移で入ってくると深海から浮上して始まる）
      std::string backTarget;
      std::string backTransition;
      if (diveParams_.enabled && LookupTransition(kTriggerBack, backTarget, backTransition) &&
          !backTarget.empty() && backTransition == Chaso::SceneTransitions::kDive) {
        StartLeaving(backTarget, machine);
        Chaso::Log::Print("[StageSelectScript] back -> dive -> " + backTarget);
        return;
      }
      if (RequestTransition(kTriggerBack)) {
        MarkDecided(machine);
        Chaso::Log::Print("[StageSelectScript] back");
      }
      return;
    }
    // 見せ用デモ（クリア / エフェクト）：毎回決まった面を遊ぶので、少し見せてからカーソルをそこへ動かす
    // （クリア直後は新しく開いた面が選ばれて金の輪が付いた状態で始まるので、それを見せてから戻す）
    if (TransitionDemo::UsesFixedStage() && demoT_ >= TransitionDemo::kSelectMoveAt &&
        selected_ != TransitionDemo::FixedStage() && prog.IsUnlocked(TransitionDemo::FixedStage())) {
      SetSelected(TransitionDemo::FixedStage());
    }
    // 見せ用デモ：選択中の面で自動出航（未解放なら解放済みの一番奥へ寄せる）
    if (TransitionDemo::kEnabled && demoT_ >= TransitionDemo::kSelectHold) {
      if (selected_ == kShoreIndex || !prog.IsUnlocked(selected_)) SetSelected(prog.HighestUnlocked());
      confirm = true;
    }

    if (!confirm) return;
    // 浜辺：UI を消し、カメラを砂浜の上へ寄せきってから浜辺シーンへ遷移する（ShoreLeavingState）
    if (selected_ == kShoreIndex) {
      machine.ChangeState<ShoreLeavingState>();
      Chaso::Log::Print("[StageSelectScript] go to shore");
      return;
    }
    // 出航: 未解放なら揺らして止め、解放済みなら選択を記録して遷移する
    if (!prog.IsUnlocked(selected_)) {
      shake_ = 1.0f;
      return;
    }
    StageProgress::Get().SetLastSelected(selected_);
    // 行き先と演出は遷移表で引く（遷移先が $arg なら選んだステージのシーン名になる）
    std::string target;
    std::string transition;
    if (!LookupTransition(kTriggerStage, target, transition, StageProgress::Info(selected_).sceneName) ||
        target.empty()) {
      Chaso::Log::Print("[StageSelectScript] scene flow has no target for 'stage'");
      return;
    }
    // 演出が dive なら UI フェード → 飛び込みを挟んでから遷移する（LeavingState へ）
    if (diveParams_.enabled && transition == Chaso::SceneTransitions::kDive) {
      StartLeaving(target, machine);
      Chaso::Log::Print("[StageSelectScript] start -> dive -> " + target);
      return;
    }
    if (RequestSceneChange(target)) {
      MarkDecided(machine);
      Chaso::Log::Print("[StageSelectScript] start -> " + target);
    } else {
      Chaso::Log::Print("[StageSelectScript] scene change refused: " + target);
    }
  }

  /// @brief マウス位置がどの面の丸に重なっているかを調べる（判定半径は丸より 10px 大きい）
  /// @param mx マウスの X（実画面座標）
  /// @param my マウスの Y（実画面座標）
  /// @return 重なっている面の番号（0 始まり。浜辺なら kShoreIndex）。どれにも重なっていなければ kNoNode
  int HitTestNodes(float mx, float my) const {
    for (int i = kShoreIndex; i < StageProgress::kStageCount; ++i) {
      const Chaso::Vector2 c = NodePos(i);
      const float dx = mx - X(c.x), dy = my - Y(c.y);
      const float r = S(kNodeR + 10.0f);
      if (dx * dx + dy * dy <= r * r) return i;
    }
    return kNoNode;
  }

  /// @brief カメラを向かう先（海 / 波打ち際 / 砂浜）へ 1 フレーム分滑らせる
  /// @param deltaTime 経過時間（秒）
  /// @param view 向かう先
  /// @param speedUp 移動の速さの倍率（出航・戻るときに速める）
  /// @return 元の位置（海の上）にいるなら true
  /// @note 海⇔波打ち際（shoreBlend_）と 波打ち際⇔砂浜（sandBlend_）を同時に進めるので、
  ///       海から一気に砂浜へ向かうときも途中で止まらない。
  ///       浮上・飛び込みの演出がカメラを動かしている間は触らない。
  ///       元の X は、演出が止まってから最初に呼ばれたときのカメラ位置を覚える
  bool UpdateShoreCamera(float deltaTime, ShoreView view, float speedUp = 1.0f) {
    const auto atHome = [this] { return shoreBlend_ <= 0.0f && sandBlend_ <= 0.0f; };
    if (rise_.IsMoving() || dive_.IsActive()) return atHome();
    auto cam = WaterCameraFx::FindMainCamera(GetScene());
    Chaso::TransformComponent *tr = cam ? cam->GetComponent<Chaso::TransformComponent>() : nullptr;
    if (!tr) return true;
    if (!camHomeValid_) {
      camHomeX_ = tr->position.x;
      camHomeValid_ = true;
    }
    const float step = deltaTime * speedUp / (std::max)(shoreSlideTime_, 1e-3f);
    const auto approach = [step](float &v, float target) {
      v = (v < target) ? (std::min)(v + step, target) : (std::max)(v - step, target);
    };
    approach(shoreBlend_, view == ShoreView::Sea ? 0.0f : 1.0f);
    approach(sandBlend_, view == ShoreView::Sand ? 1.0f : 0.0f);
    tr->position.x = camHomeX_ + shoreCameraX_ * WaterCameraFx::Smooth01(shoreBlend_) +
                     (shoreSandX_ - shoreCameraX_) * WaterCameraFx::Smooth01(sandBlend_);
    return atHome();
  }

  /// @brief 選択中の面を変え、変わったときは丸を弾ませる
  /// @param index 新しく選ぶ面の番号（0 始まり）
  void SetSelected(int index) {
    if (index == selected_) return;
    selected_ = index;
    bump_ = 1.0f;
  }

  // ------------------------------------------------------------------
  // 出航：UI フェード → 飛び込み → 遷移（Result と同じ流れ）
  // ------------------------------------------------------------------

  // 退出演出そのもの（UI フェード → 飛び込み → dive 遷移の要求）は LeavingState::OnUpdate にある

  /// @brief 面を選ぶ状態から始める（OnCreate で呼ぶ）
  void EnterChoosing();

  /// @brief 退出演出（UI フェード → 飛び込み）を始める
  /// @param target 飛び込み後に遷移するシーン名
  /// @param machine 遷移を予約するステートマシン
  void StartLeaving(const std::string &target, StateMachine<StageSelectScript> &machine);

  /// @brief 遷移を要求済みにする（以後は入力を受け付けない）
  /// @param machine 遷移を予約するステートマシン
  void MarkDecided(StateMachine<StageSelectScript> &machine);

  /// @brief 演出なしで遷移を要求し、通れば遷移待ちへ、通らなければ選択画面へ戻す
  /// @param target 遷移先のシーン名
  /// @param machine 遷移を予約するステートマシン
  void LeaveDirectly(const std::string &target, StateMachine<StageSelectScript> &machine);

  /// @brief 退出を取り消し、UI を表示して再び操作できる状態へ戻す
  /// @param machine 遷移を予約するステートマシン
  void CancelLeave(StateMachine<StageSelectScript> &machine);

  /// @brief 色の不透明度に UI 全体のフェード量（uiAlpha_）を掛ける
  /// @param c 元の色
  /// @return フェードを反映した色
  Chaso::Vector4 Ui(const Chaso::Vector4 &c) const { return {c.x, c.y, c.z, c.w * uiAlpha_}; }
  /// @brief UI のフェードを反映して Chaso::DrawString / DrawBox / DrawLine / DrawCircle / DrawTriangle を呼ぶラッパー群
  /// @note 引数は各 Chaso::Draw* と同じ（color だけ Ui() で不透明度を下げてから渡す）
  void UiString(int font, const std::string &text, const Chaso::Vector2 &pos, const Chaso::Vector4 &color,
                float scale = 1.0f, Chaso::TextAlign align = Chaso::TextAlign::Left) const {
    Chaso::DrawString(font, text, pos, Ui(color), scale, align);
  }
  void UiBox(const Chaso::Vector2 &a, const Chaso::Vector2 &b, const Chaso::Vector4 &color,
             Chaso::FillMode mode = Chaso::kFill, float feather = 1.0f) const {
    Chaso::DrawBox(a, b, Ui(color), mode, feather);
  }
  void UiLine(const Chaso::Vector2 &a, const Chaso::Vector2 &b, const Chaso::Vector4 &color,
              float thickness = 1.0f, float feather = 1.0f) const {
    Chaso::DrawLine(a, b, Ui(color), thickness, feather);
  }
  void UiCircle(const Chaso::Vector2 &c, float r, const Chaso::Vector4 &color, Chaso::FillMode mode = Chaso::kFill,
                float feather = 1.0f) const {
    Chaso::DrawCircle(c, r, Ui(color), mode, feather);
  }
  void UiTriangle(const Chaso::Vector2 &a, const Chaso::Vector2 &b, const Chaso::Vector2 &c,
                  const Chaso::Vector4 &color, Chaso::FillMode mode = Chaso::kFill, float feather = 1.0f) const {
    Chaso::DrawTriangle(a, b, c, Ui(color), mode, feather);
  }

  // ------------------------------------------------------------------
  // 設定項目（JSON。外から直接書き換えさせず、Deserialize だけが触る）
  // ------------------------------------------------------------------
  std::string titleText_ = "航路選択";
  std::string subtitleText_ = "STAGE SELECT";
  std::string fontPath_ = "Resources/fonts/Kiwi_Maru/KiwiMaru-Medium.ttf";

  float dimAlpha_ = 0.22f;
  Chaso::Vector4 panelColor_ = {0.05f, 0.06f, 0.09f, 0.78f};
  Chaso::Vector4 accentColor_ = {0.42f, 0.76f, 0.88f, 1.0f};
  Chaso::Vector4 selectedColor_ = {0.12f, 0.27f, 0.50f, 0.96f};

  float uiFadeTime_ = 0.35f;
  float shoreCameraX_ = -52.0f;  ///< 浜辺を選んだときのカメラの横ずれ（m。波打ち際）
  float shoreSandX_ = -125.0f;   ///< 浜辺シーンへ移る前のカメラの横ずれ（m。一面の砂浜）
  float shoreSlideTime_ = 0.9f;  ///< 海⇔波打ち際、波打ち際⇔砂浜 それぞれの移動時間（秒）

  // 浜辺へのカメラ移動（状態）
  static constexpr float kShoreReturnSpeedUp = 2.5f; ///< 出航・戻るときは速めに海へ戻す倍率
  float shoreBlend_ = 0.0f;   ///< 0 = 海（元の位置）〜 1 = 波打ち際の上
  float sandBlend_ = 0.0f;    ///< 0 = 波打ち際 〜 1 = 一面の砂浜の上
  float camHomeX_ = 0.0f;     ///< カメラの元の X（浮上が終わった位置を最初に覚える）
  bool camHomeValid_ = false; ///< camHomeX_ を覚えたか
  WaterCameraFx::DiveParams diveParams_; ///< 出航・戻るときの飛び込み（JSON の "dive*"）
  WaterCameraFx::RiseParams riseParams_; ///< Dive 遷移で入ってきたときの浮上（JSON の "rise*"）
  UnderwaterLook::Params look_;          ///< 水中の見た目（JSON の "underwater"）

  // ------------------------------------------------------------------
  // 状態
  // ------------------------------------------------------------------
  int headingFont_ = -1;
  int nameFont_ = -1;
  int nodeFont_ = -1;
  int labelFont_ = -1;
  float fontScale_ = 1.0f;

  StateMachine<StageSelectScript> fsm_; ///< 面の選択 / 退出演出 / 遷移待ち
  int selected_ = 0;
  int highlight_ = -1; ///< 今回新しく解放された面（金の輪で知らせる）
  float time_ = 0.0f;
  float bump_ = 0.0f;
  float shake_ = 0.0f;
  float demoT_ = 0.0f; ///< 見せ用デモ：UI が出てからの経過（TransitionDemo）
  float lastMouseX_ = 0.0f;
  float lastMouseY_ = 0.0f;

  static constexpr const char *kTriggerBack = "back";   ///< 遷移表のきっかけ名（ESC）
  static constexpr const char *kTriggerStage = "stage"; ///< 遷移表のきっかけ名（出航）
  static constexpr const char *kTriggerShore = "shore"; ///< 遷移表のきっかけ名（浜辺シーンへ）
  float uiAlpha_ = 1.0f;
  float uiFadeIn_ = -1.0f;
  WaterCameraFx::DiveSequence dive_;
  WaterCameraFx::RiseSequence rise_;
  WaterCameraFx::Bubbles bubbles_;
};

// ======================================================================
// 状態クラス（State パターン）
// ======================================================================

/// @brief 面を選んでいる状態。入力を受け付け、出航・戻るを決めたら次の状態を予約する
class StageSelectScript::ChoosingState : public IState<StageSelectScript> {
public:
  /// @brief 見せ用デモの時間を測り、入力を処理する
  void OnUpdate(StageSelectScript &owner, StateMachine<StageSelectScript> &machine, float deltaTime) override {
    // 見せ用デモ：UI が出てからの時間を測る（kSelectHold 秒で選択中の面へ自動出航）
    if (TransitionDemo::kEnabled && owner.uiFadeIn_ < 0.0f) owner.demoT_ += deltaTime;
    owner.HandleInput(machine);
    // 浜辺を選んでいる間はカメラを波打ち際の上へ滑らせ、面を選び直したら海へ戻す
    owner.UpdateShoreCamera(deltaTime, owner.selected_ == kShoreIndex ? ShoreView::Shore : ShoreView::Sea);
  }
  /// @brief 状態名
  /// @return "Choosing"
  const char *Name() const override { return "Choosing"; }
};

/// @brief 出航・戻るを決めた後の退出演出（UI フェード → 飛び込み → dive 遷移の要求）を進める状態
/// @details 経過時間・遷移先・要求済みフラグはこの状態だけが使うので、本体ではなくここに持つ。
class StageSelectScript::LeavingState : public IState<StageSelectScript> {
public:
  /// @brief 遷移先を受け取る
  /// @param target 飛び込み後に遷移するシーン名
  explicit LeavingState(std::string target) : target_(std::move(target)) {}
  /// @brief UI を消し、飛び込みを進め、暗くなりきったら遷移を要求する
  /// @note 飛び込みを始められないときは素の遷移で送り、遷移も通らなければ選択画面へ戻す
  void OnUpdate(StageSelectScript &owner, StateMachine<StageSelectScript> &machine, float deltaTime) override;
  /// @brief 状態名
  /// @return "Leaving"
  const char *Name() const override { return "Leaving"; }

private:
  std::string target_;     ///< 飛び込み後に遷移するシーン
  float time_ = 0.0f;      ///< 退出を始めてからの経過時間（秒）
  bool requested_ = false; ///< dive 遷移の要求が通ったか
};

/// @brief 浜辺へ行くと決めた後の状態。UI を消しながらカメラを砂浜の上へ寄せきり、"shore" 遷移を要求する
/// @details 浜辺を選んですぐ決定するとカメラが滑っている途中なので、寄せきるまで待ってから遷移する
///          （Shore シーンのカメラは寄せきった位置に置いてあるので、"cut" 遷移で景色はそのままつながる）。
class StageSelectScript::ShoreLeavingState : public IState<StageSelectScript> {
public:
  /// @brief UI を消し、カメラを砂浜へ寄せ、どちらも終わったら遷移を要求する
  /// @note 遷移が通らなければ選択画面へ戻す
  void OnUpdate(StageSelectScript &owner, StateMachine<StageSelectScript> &machine, float deltaTime) override {
    time_ += deltaTime;
    owner.uiAlpha_ = 1.0f - WaterCameraFx::Smooth01(time_ / (std::max)(owner.uiFadeTime_, 1e-3f));
    owner.uiAlpha_ = (std::max)(owner.uiAlpha_, 0.0f);
    owner.UpdateShoreCamera(deltaTime, ShoreView::Sand);
    if (owner.uiAlpha_ > 0.0f || owner.shoreBlend_ < 1.0f || owner.sandBlend_ < 1.0f) return;
    if (!owner.RequestTransition(kTriggerShore)) {
      Chaso::Log::Print("[StageSelectScript] scene flow refused 'shore'");
      owner.CancelLeave(machine);
      return;
    }
    ShoreVisit::MarkLeaving();
    owner.MarkDecided(machine);
  }
  /// @brief 状態名
  /// @return "ShoreLeaving"
  const char *Name() const override { return "ShoreLeaving"; }

private:
  float time_ = 0.0f; ///< 決めてからの経過時間（秒）
};

/// @brief 遷移を要求済みの状態。フェードを待つだけで入力は受け付けない（二重に遷移させない）
class StageSelectScript::DecidedState : public IState<StageSelectScript> {
public:
  /// @brief 何もしない
  void OnUpdate(StageSelectScript &owner, StateMachine<StageSelectScript> &machine, float deltaTime) override {
    (void)owner;
    (void)machine;
    (void)deltaTime;
  }
  /// @brief 状態名
  /// @return "Decided"
  const char *Name() const override { return "Decided"; }
};

// ======================================================================
// 定義（状態クラスが完全型になってから書く）
// ======================================================================

void StageSelectScript::EnterChoosing() {
  fsm_.ChangeState<ChoosingState>();
  fsm_.ApplyPending(*this);
}

void StageSelectScript::StartLeaving(const std::string &target, StateMachine<StageSelectScript> &machine) {
  machine.ChangeState<LeavingState>(target);
}

void StageSelectScript::MarkDecided(StateMachine<StageSelectScript> &machine) {
  machine.ChangeState<DecidedState>();
}

void StageSelectScript::LeaveDirectly(const std::string &target, StateMachine<StageSelectScript> &machine) {
  if (RequestSceneChange(target)) {
    MarkDecided(machine);
  } else {
    CancelLeave(machine);
  }
}

void StageSelectScript::CancelLeave(StateMachine<StageSelectScript> &machine) {
  uiAlpha_ = 1.0f;
  machine.ChangeState<ChoosingState>();
}

void StageSelectScript::LeavingState::OnUpdate(StageSelectScript &owner, StateMachine<StageSelectScript> &machine,
                                               float deltaTime) {
  time_ += deltaTime;
  // UI が消えきり、浜辺へ寄っていたカメラが元の位置へ戻りきるまで待ってから飛び込みを始める
  // （浜辺の上で飛び込むと砂を突き抜けるため）
  if (!owner.dive_.IsActive()) {
    owner.uiAlpha_ = 1.0f - WaterCameraFx::Smooth01(time_ / (std::max)(owner.uiFadeTime_, 1e-3f));
    const bool camHome = owner.UpdateShoreCamera(deltaTime, ShoreView::Sea, kShoreReturnSpeedUp);
    if (owner.uiAlpha_ > 0.0f || !camHome) {
      owner.uiAlpha_ = (std::max)(owner.uiAlpha_, 0.0f);
      return;
    }
    owner.uiAlpha_ = 0.0f;
    Chaso::Scene *scene = owner.GetScene();
    if (!owner.dive_.Begin(WaterCameraFx::FindMainCamera(scene), WaterCameraFx::FindWaterY(scene),
                           owner.diveParams_, owner.look_, &owner.bubbles_)) {
      Chaso::Log::Print("[StageSelectScript] dive could not start, changing scene directly");
      owner.LeaveDirectly(target_, machine);
    }
    return;
  }
  if (!owner.dive_.Update(deltaTime)) {
    owner.dive_.End(false);
    owner.LeaveDirectly(target_, machine);
    return;
  }
  // 飛び込みが終わったら dive 遷移を要求し、kLeaveRetrySeconds 通らなければ諦める
  if (!owner.dive_.IsDone() || requested_) return;
  requested_ = owner.RequestSceneChange(target_, Chaso::SceneTransitions::kDive);
  if (!requested_ && owner.dive_.DoneTime() > kLeaveRetrySeconds) {
    Chaso::Log::Print("[StageSelectScript] scene change kept failing, giving up: " + target_);
    owner.dive_.End(/*restoreCamera=*/true);
    owner.CancelLeave(machine);
  }
}

REGISTER_SCRIPT(StageSelectScript)
